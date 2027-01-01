# Одна функция для пяти ОС

Функция add складывает два Int[32]. Драйвер на C вызывает её дважды через
lang/native_abi.h. Сначала он проверяет, что 20 + 22 даёт 42. Затем прибавляет
22 к максимальному Int[32] и проверяет код переполнения, место ошибки и
сохранность предыдущего результата.

## Приложения для macOS

На Mac с установленными Command Line Tools соберите приложение для текущего
компьютера обычной командой `syntrel build`. Если нужен один файл для
Apple Silicon и Intel, добавьте `--target macos-universal`.

Из корня репозитория выполните

```sh
syntrel build --target macos-universal examples/working/average_cli.lsyn average
./average 12.5 3.5
lipo -archs average
codesign --verify --all-architectures average
```

Первая проверка выведет `Average: 8.0`. В списке архитектур должны быть
`arm64` и `x86_64`. Для сборки только одной версии используйте
`--target macos-arm64` или `--target macos-x64`. Обе содержат отметку
минимальной версии macOS 11.0. Опция macos-universal доступна только для
build. Команда targets перечисляет отдельные профили объектного кода.

Компилятор находит SDK macOS через xcrun. Переменная SDKROOT позволяет
указать абсолютный путь к другому SDK macOS. Для явного выбора архитектуры
Syntrel собирает нужные библиотеки из исходников, поэтому сборка занимает
больше времени, чем локальная. Готовый файл получает подпись ad hoc.
Для распространения через Developer ID подпись и нотариализация выполняются
отдельно.

Чтобы проверить обе версии Edge, клиента, хранилища KV и примеров с
рабочими потоками на Apple Silicon с Rosetta, выполните

```sh
sh compiler/tests/macos_process.sh build-lsyn/compiler/syntrel arm64 x86_64
```

Без списка архитектур сценарий запустит проверки для текущей архитектуры.
Сценарий извлекает каждую версию в отдельный каталог. Сервер слушает
только локальный адрес. Проверка x86_64 через Rosetta не измеряет скорость
на физическом Mac с Intel.

## Приложение Android на Kotlin

Вызовем [add](../working/fixed_add.lsyn) из Android Activity. Нужны
Android NDK (проверено с r28c), JDK 17 или 21 с `javac` и `jar` в PATH
и сборка Syntrel с LLVM для ARM, AArch64 и X86.

1. Укажите путь к установленной версии NDK. Из корня репозитория выполните

   ```sh
   export ANDROID_NDK_HOME="$ANDROID_HOME/ndk/28.2.13676358"
   syntrel build-aar examples/working/fixed_add.lsyn add MathCore.aar
   ```

   В установленном SDK можно перейти в `share/syntrel/examples/portable`
   и передать `fixed_add.lsyn` без пути. Имя файла задаёт класс
   `org.syntrel.MathCore`. Для каждой функции выберите отдельное имя класса.

2. Создайте проект Android с Kotlin и минимальным API 24 или выше.
   Скопируйте архив в `app/libs`. Добавьте в `app/build.gradle.kts`

   ```kotlin
   dependencies {
       implementation(files("libs/MathCore.aar"))
   }
   ```

3. Замените код стартовой Activity на [MainActivity.kt](MainActivity.kt).
   Подставьте имя пакета вашего приложения в первой строке. Запустите
   приложение. На экране появится `42`. Введите `2147483647` и `1`,
   нажмите **Add with Syntrel**. Ожидается `Int32 overflow`.

Для сложения достаточно типизированного вызова

```kotlin
val sum = MathCore.evaluate(20, 22)
if (sum.status == MathCore.OK) println(sum.value)
```

[Таблица типов](#типы-мобильных-функций) описывает доступные сигнатуры.
Для ручной работы с буферами метод `MathCore.call(input, output)` принимает два разных
массива байтов. В этом примере вход содержит два Int32 подряд, выход
занимает четыре байта. Порядок байтов — от младшего к старшему.
Читайте результат только при статусе `MathCore.OK`. При ошибке содержимое
выходного массива сохраняется. Для явных лимитов используйте
`MathCore.limited(input, output, steps, depth, site)`, где `steps` и
`depth` — неотрицательные Long, а `site` — IntArray(1) для номера
места ошибки. Ноль шагов означает нулевой бюджет.

Для проверки из репозитория укажите запущенный эмулятор из `adb devices`
и добавьте `adb` и `d8` из Android SDK в PATH.

```sh
python3 -B compiler/tests/cli_aar.py build-lsyn/compiler/syntrel --emulator emulator-5554
```

Без `--emulator` тест собирает 28 AAR, проверяет четыре архитектуры
в каждом архиве и компилирует Java-клиент без обращения к устройствам.
Как и в iOS, доступны вычислительные функции без консоли, файлов,
задач, запуска процессов и TCP. Долгие вызовы выполняйте вне потока UI.

## Приложение iOS на SwiftUI

Соберём приложение для iOS 15 и новее. SwiftUI отвечает за поля ввода и
показ результата. Функция [add](../working/fixed_add.lsyn) на Syntrel
складывает два Int32 и сообщает о переполнении.

1. На Mac с Xcode выполните из корня репозитория

   ```sh
   syntrel build-xcframework examples/working/fixed_add.lsyn add MathCore.xcframework
   ```

   Имя каталога определяет имя модуля Swift. Начните его с латинской буквы,
   дальше допустимы латинские буквы, цифры и подчёркивания. Команда создаёт
   новый каталог и сохраняет существующие файлы. Для повторной сборки с тем
   же именем укажите другой родительский каталог.

2. В Xcode создайте проект iOS App с интерфейсом SwiftUI. Перетащите
   MathCore.xcframework в раздел Frameworks, Libraries, and Embedded Content
   цели приложения. Выберите Embed & Sign для этой динамической библиотеки.

3. Замените ContentView.swift содержимым [примера](ContentView.swift).
   В установленном SDK он и fixed_add.lsyn находятся в share/syntrel/examples/portable.

4. Выберите симулятор iPhone и нажмите Run. Начальные значения 20 и 22
   дадут 42. Введите 2147483647 и 1, чтобы увидеть ошибку переполнения.
   На другом экране можно вызвать ту же функцию

   ```swift
   import MathCore
   let sum = MathCore_evaluate(20, 22)
   if sum.status == MathCore_OK { print(sum.value) }
   ```

### Типы мобильных функций

Когда все аргументы и результат входят в таблицу, компилятор автоматически
добавляет `evaluate`. Порядок параметров совпадает с исходной функцией.
Можно вызывать и функции без аргументов. Объект результата содержит
`status`, `value` и `site`. Читайте `value` только при успешном статусе.
При ошибке `site` содержит номер места ошибки или ноль, если место неизвестно.

| Syntrel | Kotlin | Swift |
|---|---|---|
| Bool | Boolean | Bool |
| Int[8], Int[16], Int[32], Int[64] | Byte, Short, Int, Long | Int8, Int16, Int32, Int64 |
| UInt[8], UInt[16], UInt[32], UInt[64] | Int, Int, Long, java.math.BigInteger | UInt8, UInt16, UInt32, UInt64 |
| Float[32], Float[64] | Float, Double | Float, Double |
| Text | String | String |
| Bytes | ByteArray | Data |

Для результата также допустимы пары `(UInt[8], Bytes)` и `(UInt[8], Text)`.
Первое поле пары доступно как `tag`, второе как `value`. В Swift при наличии
строки или байтов в сигнатуре используйте `ИмяМодуляOutcome.evaluate`.
Строки и байты в результате имеют опциональный тип и отсутствуют при ошибке.

Вход ограничен 4 МиБ на строку в UTF-8 или массив байтов и 8 МиБ суммарно.
При превышении лимита Android выдаёт `IllegalArgumentException`, iOS возвращает
статус `BAD_ARGUMENT`. Некорректный UTF-16 в Java также вызывает исключение.
Для результата длиннее начального буфера 4096 байт вместе с заголовком
обёртка может повторить вычисление один раз с увеличенным буфером.

В Android проверка беззнакового аргумента до вызова Syntrel выдаёт
`IllegalArgumentException` при выходе за диапазон. Для сигнатур длиннее
255 слотов JVM и неподдерживаемых типов используйте вызовы через буферы.
Один Long или Double занимает два слота JVM, BigInteger занимает один.

### Списки и массивы

Функция [update](../working/access.lsyn) принимает `List[Int[32]]`
и возвращает пару из обновлённого списка и индекса. Она обращается к
первым двум элементам. Передайте ей как минимум два числа.

```sh
# Android
syntrel build-aar examples/working/access.lsyn update UpdateCore.aar
# iOS
syntrel build-xcframework examples/working/access.lsyn update UpdateCore.xcframework
```

```kotlin
import org.syntrel.UpdateCore

val input = intArrayOf(1, 2, 3)
val result = UpdateCore.evaluate(input)
check(result.status == UpdateCore.OK)
println(result.field_0.joinToString())
check(input.contentEquals(intArrayOf(1, 2, 3)))
```

```swift
import Foundation
import UpdateCore

let result = UpdateCoreOutcome.evaluate([1, 2, 3])
precondition(result.status == UpdateCore_OK)
precondition(result.field_0 == [14, 3, 3])
precondition(result.field_1 == 0)
```

Оба клиента получают числа 14, 3 и 3. Изменения внутри Syntrel не меняют
входной массив приложения. Для передачи пустого списка используйте
`intArrayOf()` в Kotlin или `[]` в Swift. Конкретная функция может
вернуть ошибку индексации, как в случае с update.

| Тип элемента List или Array | Массив Kotlin | Массив Swift |
|---|---|---|
| Int[8], Int[16], Int[32], Int[64] | ByteArray, ShortArray, IntArray, LongArray | [NSNumber] |
| UInt[8], UInt[16], UInt[32], UInt[64] | IntArray, IntArray, LongArray, `Array<BigInteger>` | [NSNumber] |
| Float[32], Float[64], Bool | FloatArray, DoubleArray, BooleanArray | [NSNumber] |
| Text | `Array<String>` | [String] |
| Bytes | `Array<ByteArray>` | [Data] |

Для UInt[64] в Kotlin импортируйте `java.math.BigInteger`. В Swift
числовые массивы проходят через Foundation. Для максимального UInt64
используйте `NSNumber(value: UInt64.max)`. Передавайте целые числа
без преобразования в Double.

Для `Array[T, N]` требуется ровно N элементов. Для каждого `List[T]`
стандартный предел составляет 65 536 элементов. Значения вне диапазона
и неверная длина входа вызывают `IllegalArgumentException` в Android
или возвращают `BAD_ARGUMENT` в iOS. Пределы на байты строк и двоичных
данных также распространяются на элементы коллекций.

Коллекция может быть полем структуры, записи или кортежа. Можно
использовать её в ветке Result или Option. Сами структуры тоже могут быть элементами коллекции.

### Списки структур

В [samples.lsyn](samples.lsyn) функция принимает и возвращает `List[Sample]`.
Соберите библиотеку для нужной платформы из корня проекта.

```sh
syntrel build-aar examples/portable/samples.lsyn samples SamplesCore.aar
syntrel build-xcframework examples/portable/samples.lsyn samples SamplesCore.xcframework
```

В установленном SDK файл находится в `share/syntrel/examples/portable/samples.lsyn`.
В Kotlin передайте конструктору значения в порядке объявления полей.

```kotlin
import org.syntrel.SamplesCore

val item = SamplesCore.Item(java.math.BigInteger.TEN, "Kotlin", byteArrayOf(1, 2), 42)
val result = SamplesCore.evaluate(arrayOf(item))
check(result.status == SamplesCore.OK)
check(result.value.single().field_value == 42)
```

В Swift тип элемента включает имя библиотеки.

```swift
import Foundation
import SamplesCore

let item = SamplesCoreItem(10, "Swift", Data([1, 2]), 42)
let result = SamplesCoreOutcome.evaluate([item])
precondition(result.status == SamplesCore_OK)
precondition(result.value?.first?.field_label == "Swift")
```

Один тип элемента используется повторно во входе и результате. Для разных
типов генерируются `Item`, `Item2` и далее. Для записей поля идут по имени,
для кортежей доступны `field_0`, `field_1` и далее. Элемент может содержать
числа, Bool, Text, Bytes и вложенные структуры с такими полями.
В поля элемента также можно помещать списки и массивы.

### Коллекции внутри элементов

В том же [файле](samples.lsyn) функция `stations` принимает список станций.
У каждой станции есть имя, метки, показания, две границы и пакеты байтов.
Можно передать пустой список показаний или пакетов. Границ всегда две.

```sh
syntrel build-aar examples/portable/samples.lsyn stations StationsCore.aar
syntrel build-xcframework examples/portable/samples.lsyn stations StationsCore.xcframework
```

В Kotlin для станции используется `Item`, для показания внутри неё — `Item2`.

```kotlin
import org.syntrel.StationsCore

val reading = StationsCore.Item2(java.math.BigInteger.TEN, "°C", byteArrayOf(1, 2), -2)
val station = StationsCore.Item("Север", arrayOf("воздух"), arrayOf(reading),
                                intArrayOf(-5, 10), emptyArray())
val result = StationsCore.evaluate(arrayOf(station))
check(result.status == StationsCore.OK)
check(result.value.single().field_readings.single().field_value == -2)
```

В Swift тип вложенного массива выводится из сигнатуры конструктора.

```swift
import Foundation
import StationsCore

let reading = StationsCoreItem2(10, "°C", Data([1, 2]), -2)
let station = StationsCoreItem("Север", ["воздух"], [reading], [-5, 10], [])
let result = StationsCoreOutcome.evaluate([station])
precondition(result.status == StationsCore_OK)
precondition(result.value?.first?.field_readings.first?.field_value == -2)
```

Проверки размера применяются и внутри станции. Лимит памяти общий для всех
станций одного вызова. Во время вызова не меняйте переданные массивы.

### Вложенные коллекции

Можно сочетать List и Array. Например, `List[List[Text]]` принимает строки
разной длины, включая пустые. В `Array[List[Bytes], 2]` нужны ровно два
списка байтовых массивов. В `List[Array[UInt[16], 2]]` каждая строка
должна содержать два числа.

[Функция replace_cell](../working/indexed_updates.lsyn) меняет одну ячейку
матрицы `Array[Array[UInt[8], 2], 2]`. Выберите команду для своей платформы.

```sh
# Android
syntrel build-aar examples/working/indexed_updates.lsyn replace_cell MatrixCore.aar
# iOS
syntrel build-xcframework examples/working/indexed_updates.lsyn replace_cell MatrixCore.xcframework
```

```kotlin
import org.syntrel.MatrixCore

val grid = arrayOf(intArrayOf(0, 1), intArrayOf(255, 254))
val result = MatrixCore.evaluate(grid, 1, 0, 7)
check(result.status == MatrixCore.OK && grid[1][0] == 255)
println(result.value.contentDeepToString())
```

```swift
import Foundation
import MatrixCore

let grid: [[NSNumber]] = [[0, 1], [255, 254]]
let result = MatrixCoreOutcome.evaluate(grid, 1, 0, 7)
precondition(result.status == MatrixCore_OK && grid[1][0] == 255)
precondition(result.value == [[0, 1], [7, 254]])
```

Проверяется длина каждого ряда и диапазон каждого элемента. На входе
и выходе независимо учитывается общее число элементов вложенных коллекций,
включая сами ряды. В примере расходуется 6 единиц, две строки и четыре
числа. Лимит по умолчанию составляет 524 288 единиц. Он ограничивает
память клиента, даже если исходные строки используют одно хранилище
в Syntrel. При превышении лимита на выходе возвращается `OUTPUT_SIZE`.
Для обработки более крупных данных можно воспользоваться вызовом
через буферы.

У среды выполнения есть отдельный лимит памяти списков. Например,
32 768 рядов по 15 чисел UInt[8] укладываются в бюджет клиента, но
в Syntrel для них требуется больше стандартных 16 МиБ с учётом
служебных данных. В таком случае статус вызова равен `LIST_MEMORY`.
Разбейте входные данные на меньшие части.

### Структуры, записи и кортежи

[Функция inspect](../working/text_bytes.lsyn) возвращает запись с тремя
полями. Можно сразу прочитать байты и два счётчика. Выберите команду
для нужной платформы и подключите библиотеку, как в примере с MathCore.

```sh
# Android
syntrel build-aar examples/working/text_bytes.lsyn inspect InspectCore.aar
# iOS
syntrel build-xcframework examples/working/text_bytes.lsyn inspect InspectCore.xcframework
```

```kotlin
import org.syntrel.InspectCore

val info = InspectCore.evaluate("Я🌍")
check(info.status == InspectCore.OK)
println("${info.field_bytes} bytes, ${info.field_scalars} scalars")
check(info.field_binary.contentEquals("Я🌍".toByteArray()))
```

```swift
import Foundation
import InspectCore

let info = InspectCoreOutcome.evaluate("Я🌍")
precondition(info.status == InspectCore_OK)
print("\(info.field_bytes) bytes, \(info.field_scalars) scalars")
precondition(info.field_binary == Data("Я🌍".utf8))
```

Оба примера выводят `6 bytes, 2 scalars`. Буква Я занимает два байта
UTF-8, символ 🌍 ещё четыре.

Аргумент составного типа передаётся по полям. Для `struct` важен
порядок объявления, для `record` — порядок имён по возрастанию, для
кортежа — порядок элементов. Например, `record(z: UInt[64], a: Bool)`
передаётся двумя аргументами, сначала `a`, затем `z`. Вложенные поля
раскрываются на месте родительского поля.

Результат содержит свойства с префиксом `field_`. Путь `packet.label`
превратится в `field_packet_label`, а первый элемент кортежа в `field_0`.
При совпадении имён каждому следующему добавляются подчёркивания справа
до первого свободного имени. У пар с однобайтовым признаком из примера
WebSocket сохраняется интерфейс `tag` и `value`.

Поддерживаются непустые составные типы из значений таблицы и коллекций, включая
вложенные структуры, записи и кортежи. Имена полей должны состоять из
латинских букв, цифр и подчёркиваний. Для результата допускается до 255
конечных полей. Для входа действует общий предел в 255 слотов JVM.
Для нескольких строк и массивов байтов автоматический повтор выделяет
до 8 МиБ под данные плюс заголовки и числа. Если сериализованные копии
общих данных не помещаются, используйте `call` с собственным буфером.

### Result и Option на мобильных платформах

Функция [decode](../working/text_bytes.lsyn) возвращает
`Result[Text, EncodingError]`. Она добавляет восклицательный знак к тексту.
Если вход содержит некорректный UTF-8, функция сообщает позицию начала
повреждённой последовательности в байтах, считая с нуля.

```sh
# Android
syntrel build-aar examples/working/text_bytes.lsyn decode DecodeCore.aar
# iOS
syntrel build-xcframework examples/working/text_bytes.lsyn decode DecodeCore.xcframework
```

Сначала проверьте `status`. Если выполнение прервано, например из-за
переполнения, обе ветки результата отсутствуют. При успешном выполнении
проверьте `isOk` или `isErr`. Для входа из байтов 65 и 255 оба примера
покажут `InvalidUtf8 at byte 1`.

```kotlin
import org.syntrel.DecodeCore

val reply = DecodeCore.evaluate(byteArrayOf(65, -1))
val label = when {
    reply.status != DecodeCore.OK -> "Runtime error ${reply.status}"
    reply.isOk -> reply.value
    else -> "${reply.errorCase} at byte ${reply.error}"
}
println(label)
```

```swift
import Foundation
import DecodeCore

let reply = DecodeCoreOutcome.evaluate(Data([65, 255]))
if reply.status != DecodeCore_OK {
    print("Runtime error \(reply.status)")
} else if reply.isOk, let text = reply.value {
    print(text)
} else if reply.isErr, let kind = reply.errorCase {
    print("\(kind) at byte \(reply.error)")
}
```

У `Option[T]` используйте `isSome` и `isNone`. Читайте `value` только
при `isSome`. Так `Some(0)` отличается от `None` даже при нулевом
значении неактивного числового поля.

Поддерживаются возвращаемые `Result[T, E]` и `Option[T]`, где T и E
входят в таблицу выше или равны Unit. Для Unit поле данных не создаётся.
У `Result` значение ветки Ok находится в `value`, значение Err в `error`.
Тип T также может быть структурой, записью или кортежем. В этом случае
читайте свойства `field_*` только при `isOk` или `isSome`.
Тип E также может быть перечислением с вариантами без данных или с одним
полем одного общего типа. В этом случае `errorCase` содержит имя варианта,
а `hasErrorValue` показывает, есть ли данные. Для перечисления без полей
доступно только имя варианта и признаки веток. Генератор поддерживает до
1024 вариантов с именами из латинских букв, цифр и подчёркиваний.
Для передачи Result и Option в качестве аргументов используйте буферы.

### Своя функция

Замените исходник, функцию и имя модуля в команде сборки. Например, для
разбора кадра WebSocket из Edge выполните

```sh
# Android
syntrel build-aar examples/edge/http/websocket/portable.lsyn inspect FrameCore.aar
# iOS
syntrel build-xcframework examples/edge/http/websocket/portable.lsyn inspect FrameCore.xcframework
```

Передайте маскированный клиентский кадр как есть. В обоих примерах
получится текст `Hello`.

```kotlin
import org.syntrel.FrameCore

val wire = byteArrayOf(-127, -123, 55, -6, 33, 61, 127, -97, 77, 81, 88)
val frame = FrameCore.evaluate(wire)
if (frame.status == FrameCore.OK && frame.tag == 1) {
    println(String(frame.value, Charsets.UTF_8))
}
```

```swift
import Foundation
import FrameCore

let wire = Data([0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58])
let frame = FrameCoreOutcome.evaluate(wire)
if frame.status == FrameCore_OK, frame.tag == 1, let bytes = frame.value {
    print(String(decoding: bytes, as: UTF8.self))
}
```

`status` сообщает об успешном выполнении функции Syntrel. При успехе
[парсер Edge](../edge/http/websocket/portable.lsyn) возвращает в `tag`
0 для неполного кадра, 1 для готового сообщения и 2 для ошибки протокола.

Для управления буферами вручную используйте `FrameCore_call` в Swift.
Аргументы и результат передаются в отдельных
буферах по [правилам ABI](../../compiler/include/lang/native_abi.h).
Числа хранятся в порядке little-endian. Для Bytes перед данными идёт
восьмибайтовая длина. Передавайте реальные размеры буферов и отдельный
UInt32 для места ошибки. При ошибке результат остаётся прежним.
Вариант FrameCore_limited позволяет задать бюджет шагов и глубину вызовов.
[Пример Swift](../../compiler/tests/fixtures/ios/main.swift) показывает,
как проверить результат и различать ошибки.

Поддерживаются вычисления, Int, Float, строки, байты и списки. Операции
ввода-вывода, сетевые подключения, дочерние процессы и задачи оставьте
приложению. Для устройства собирается arm64, для симулятора — arm64 и
x86_64. Сборку и линковку можно повторить из репозитория

```sh
python3 -B compiler/tests/cli_xcframework.py build-lsyn/compiler/syntrel
```

Добавьте `--simulator UDID` с идентификатором запущенного симулятора из
`xcrun simctl list devices booted`, чтобы проверить выполнение Swift-клиента.

## Консольное приложение для Windows

Для сборки на Linux или macOS установите Zig и добавьте его в PATH.
Проверено с Zig 0.16.0. Из корня репозитория выполните

```sh
syntrel build --target windows-x64 examples/working/join_args.lsyn join.exe
```

В установленном SDK пример находится в `share/syntrel/examples/portable/join_args.lsyn`.
Для проекта с точкой входа можно передать каталог вместо пути к файлу.
Выберите профиль по архитектуре Windows.

| Профиль | Формат | Процессор |
|---|---|---|
| windows-x64 | PE32+ | x86-64 |
| windows-arm64 | PE32+ | ARM64 |
| windows-386 | PE32 | i686 с SSE2 |

Скопируйте join.exe на целевую машину. Программа использует системные
библиотеки Windows и Universal CRT. Устанавливать Syntrel или Zig на неё
не требуется. В PowerShell с терминалом UTF-8 выполните

```powershell
.\join.exe " / " "Москва" "東京" "🌍"
```

Ожидаемый вывод — `Москва / 東京 / 🌍`. Аргументы принимаются в UTF-16,
программа получает Text в UTF-8. При перенаправлении стандартный вывод
сохраняет байты программы, включая LF. Программа не меняет кодовую страницу
терминала. Для второго примера соберите `compiler/tests/fixtures/portable_tasks.lsyn`
и передайте две строки. Два задания вычислят результаты параллельно.

Поддерживаются консольный вывод, аргументы, Int, Float, Text, Bytes, списки,
группы задач, файлы, stdin, локальный TCP, проверка стека, трассировка и лимиты шагов
и времени. Для захвата вывода дочерних процессов и отдельного
тайм-аута вывода Windows-сборка пока выдаёт E_TARGET.
Для сборки с `--target` режим `--session` недоступен.

При сборке приложения `build` и `emit-process` используют MinGW.
Для вызова из C команды `emit-object` и `emit-entry` сохраняют MSVC для
windows-x64 и windows-arm64. Для MinGW выбирайте windows-x64-gnu,
windows-arm64-gnu или windows-386.

### Копирование файлов в Windows

Соберите тот же пример, который используется в Linux.

```sh
syntrel build --target windows-x64 examples/working/file_copy.lsyn copy.exe
```

Перенесите copy.exe на Windows и откройте PowerShell в каталоге с исходным
файлом. Для двоичного копирования достаточно двух путей. Пример с проверкой
текста и сбросом данных на диск выглядит так

```powershell
.\copy.exe "Текст.txt" "Моя копия.txt" --text --sync-data
```

Если исходный файл содержит некорректный UTF-8, программа вернёт
`FileError.InvalidUtf8` и оставит предыдущую копию на месте.
Запись создаёт новый файл в том же каталоге и заменяет имя назначения
после успешной записи. На файловых системах с ACL для нового файла
запрашиваются права текущего пользователя. Старый список разрешений
не копируется. Если система запрещает замену открытого файла,
закройте его и повторите операцию. Ключ `--sync-data` вызывает
FlushFileBuffers перед переименованием.

Используйте обычные локальные пути. Имена устройств вроде NUL, сетевые
пути UNC и альтернативные потоки NTFS не принимаются. Для чтения доступны
`files.read_at`, `files.chunks`, `files.text_chunks`, `files.lines` и
параллельные задания. Для stdin можно передать файл или канал. Тайм-аут
чтения поддерживается для канала Windows с PeekNamedPipe. Терминал с
заданным тайм-аутом возвращает `FileError.Unavailable`.

### Журнал KV в Windows

Соберите [KV](../kv/README.md) из корня репозитория.

```sh
syntrel build --target windows-x64 examples/kv/src/main.lsyn kv.exe
```

Перенесите kv.exe в пустой каталог Windows. В PowerShell выполните

```powershell
.\kv.exe store.log put city Казань
.\kv.exe store.log get city
.\kv.exe store.log put city Омск
.\kv.exe store.log recover compact.log
.\kv.exe compact.log get city
```

Первое чтение выдаст Казань, второе — Омск. Для собственного журнала
используйте `files.append_bytes`, а для замены снимка — `files.replace_bytes`.
Передайте ожидаемый размер и заголовок с номером поколения. При результате
`false` перечитайте файл и пересчитайте изменение. Все процессы должны
использовать этот протокол. Обычная запись через `files.write_bytes` в
блокировке не участвует. Для условной замены файл должен принадлежать
текущему пользователю и иметь единственную жёсткую ссылку.

Для проверки соберите тесты командой
`python3 compiler/tests/windows_commit.py build syntrel windows-x64 win-commit`.
Перенесите каталог win-commit и compiler/tests/windows_commit.py на Windows.
На локальном томе с поддержкой жёстких ссылок запустите
`python windows_commit.py run win-commit`. Тест одновременно запускает четыре
процесса и проверяет, что запись выполняет только один.

### Локальный HTTP в Windows

Из корня репозитория соберите рабочий процесс Edge.

```sh
syntrel build --target windows-x64 examples/edge/src/worker.lsyn edge.exe
```

Перенесите edge.exe и три файла из examples/edge в один каталог на Windows.
Понадобятся sites.json, site.json и beta.json. В PowerShell запустите

```powershell
.\edge.exe --http-local sites.json
```

Программа напечатает адрес с автоматически выбранным портом. Во втором окне
подставьте этот адрес вместо 127.0.0.1:12345.

```powershell
curl.exe -H "Host: alpha.test" http://127.0.0.1:12345/
```

Ожидаемый ответ — `Hello, Syntrel`. Завершите процесс сочетанием Ctrl+C.
Сервер принимает соединения только на 127.0.0.1. В этом режиме работают
один процесс и HTTP/1.1. Передача общего слушающего сокета от супервизора
в Windows пока недоступна.

Для автоматической проверки соберите программы на машине с SDK.

```sh
python3 compiler/tests/windows_tcp.py build syntrel windows-x64 win-tcp
```

Скопируйте win-tcp и compiler/tests/windows_tcp.py на Windows и выполните
`python windows_tcp.py run win-tcp`. Тесты проверяют в том числе отмену задач,
медленного читателя, отклонение повреждённой конфигурации и обновление
ответа без перезапуска Edge. Для x86 и ARM64 замените профиль при сборке.

### Дробные числа на Windows

Во всех трёх профилях можно использовать Float[32] и Float[64].
Соберите [пример](../working/average_cli.lsyn) на машине с Zig.

```sh
syntrel build --target windows-x64 examples/working/average_cli.lsyn average.exe
```

Перенесите файл на Windows x64 и выполните в PowerShell
`./average.exe 1.25 2.5`. Ожидается строка `Average: 1.875`.
Десятичный разделитель в программе — точка независимо от настроек региона.

### Проверка на Windows

На машине сборки из репозитория подготовьте отдельный каталог для тестов.

```sh
python3 compiler/tests/windows_process.py build syntrel windows-x64 win-test
```

Перенесите каталог win-test и файл compiler/tests/windows_process.py на
целевую машину. В PowerShell рядом с ними запустите

```powershell
python windows_process.py run win-test
```

Для запуска через настроенный Wine на совместимом процессоре подойдёт
`WINEDEBUG=-all python3 compiler/tests/windows_process.py run win-test wine`.
Проверяются кавычки, пробелы, пустая строка и Unicode в аргументах, большие
числа, Float[32] и Float[64], два задания, диагностика глубокой рекурсии, лимит шагов и завершение
бесконечного цикла по таймеру с кодом 124. Отдельная программа вызывает
парсер WebSocket из Edge через интерфейс C и проверяет обрезанные кадры.

Для файлов, лимитов, параллельного чтения и stdin повторите обе команды
с `windows_files.py` вместо `windows_process.py` и новым каталогом
`win-files`. Переносите весь каталог, включая pipe.exe. Этот помощник
создаёт канал Windows и держит его открытым без данных до срабатывания
тайм-аута чтения.

## Консольное приложение для Android

Для сборки понадобится Android NDK. Проверена версия 28.2.13676358 на macOS.
Укажите путь к установленной версии NDK. Пример для стандартного каталога
Android Studio на macOS из корня репозитория

```sh
export ANDROID_NDK_HOME="$HOME/Library/Android/sdk/ndk/28.2.13676358"
syntrel build --target android-arm64 examples/working/file_copy.lsyn copy-android
```

В установленном SDK исходник находится в
`share/syntrel/examples/portable/file_copy.lsyn`. Сборщик сначала проверит
ANDROID_NDK_HOME, затем ANDROID_NDK_ROOT. Если обе переменные пусты,
он ищет нужный компилятор NDK в PATH. При ошибке в явно заданном пути
сборка остановится с E_TOOLCHAIN.

| Цель | ABI Android | Компилятор в PATH |
|---|---|---|
| android-arm64 | arm64-v8a | aarch64-linux-android24-clang++ |
| android-arm | armeabi-v7a | armv7a-linux-androideabi24-clang++ |
| android-x64 | x86_64 | x86_64-linux-android24-clang++ |
| android-386 | x86 | i686-linux-android24-clang++ |

Результат — статический исполняемый файл ELF с Bionic для API 24.
Он принимает аргументы из командной строки. Например, в оболочке
с правом запуска и записи в текущий каталог вызовите
`./copy-android input.txt output.txt --text`. Программа проверит UTF-8
и запишет копию. Сборка APK, графический интерфейс и интеграция с
жизненным циклом Android остаются отдельными задачами. Для подключения
функции к нативному проекту см. шаги 3–5 ниже.

Для проверки на Linux с Python 3 и QEMU user mode после настройки NDK
запустите из корня репозитория

```sh
sh compiler/run-linux-check.sh syntrel android-arm64 qemu-aarch64
```

Сценарий проверяет формат ELF, метку API, локальный TCP, замену файлов,
чтение за границей 4 ГиБ, задачи и лимиты. Каталог для временных файлов
должен поддерживать разреженные файлы. В ограниченном контейнере
32-битные программы могут завершиться при старте Bionic. Для проверки
x86 и ARMv7 использована виртуальная машина Linux. Числовые тесты ARM64
дополнительно прошли в эмуляторе Android.

### Дробные числа на Android

Для всех четырёх профилей Android доступна кросс-сборка программ с Float[32]
и Float[64]. Пример для отдельного запущенного эмулятора ARM64 с настроенным
adb выполняется из корня репозитория.

```sh
syntrel build --target android-arm64 examples/working/average_cli.lsyn average
adb push average /data/local/tmp/average
adb shell chmod 755 /data/local/tmp/average
adb shell /data/local/tmp/average 1.25 2.5
# Average: 1.875
```

На Android для `build --target` пока недоступны захват вывода
дочерних процессов и `--session`.

## Статическое приложение для Linux

Чтобы собрать целую программу для Linux, установите Zig на машине сборки
и сделайте `zig` доступным через PATH. Проверено с Zig 0.16.0. При первой
сборке Zig подготавливает системные библиотеки. Для самого приложения
достаточно одного исполняемого файла. В проекте с точкой входа выполните

```sh
syntrel targets
syntrel build --target linux-mipsle . my-app
```

Выберите доступную цель из списка. Обычная команда `syntrel build` без
`--target` сохраняет прежнюю сборку для хоста и не требует Zig.

| Цель | Архитектура и ABI | Эмулятор для проверки |
|---|---|---|
| linux-mipsle | MIPS32r2, little-endian, O32 soft-float | qemu-mipsel |
| linux-mips | MIPS32r2, big-endian, O32 soft-float | qemu-mips |
| linux-mips64le | MIPS64r2, little-endian, N64 hard-float | qemu-mips64el |
| linux-mips64 | MIPS64r2, big-endian, N64 hard-float | qemu-mips64 |
| linux-arm | ARMv7-A, VFPv3-D16, hard-float | qemu-arm |
| linux-arm64 | AArch64 | qemu-aarch64 |
| linux-386 | i686 с SSE2 (Pentium 4) | qemu-i386 |
| linux-x64 | x86-64, статический PIE | qemu-x86_64 |
| linux-riscv64 | RV64GC, LP64D | qemu-riscv64 |
| linux-loong64 | LoongArch64, LP64D, объектный ABI v1 | qemu-loongarch64 |
| linux-ppc64le | POWER8, little-endian, ELFv2 | qemu-ppc64le |
| linux-ppc64 | PowerPC64, big-endian, musl ELFv2 | qemu-ppc64 |
| linux-s390x | IBM Z, z10, big-endian | qemu-s390x |

При выборе профиля проверьте набор инструкций процессора и разрядность ОС.
Например, для роутера с 32-битным ядром MIPS little-endian и поддержкой
MIPS32r2 выберите linux-mipsle. У linux-mips64le другие требования к ядру
и аппаратной арифметике. Для вызова из C на PowerPC64 big-endian
проверьте ABI вызывающей программы. Объект linux-ppc64 требует ELFv2.

Пример из корня репозитория собирает локальный TCP-сервер и копирование
файлов для MIPS little-endian. Сервер печатает номер порта, обслуживает
два соединения на 127.0.0.1 и завершает работу. Программа копирования
принимает пути источника и назначения. С ключом `--text` она проверяет
UTF-8 до замены файла, а `--sync-data` запрашивает сброс данных на диск.

```sh
syntrel build --target linux-mipsle compiler/tests/fixtures/tcp_echo.lsyn server
syntrel build --target linux-mipsle examples/working/file_copy.lsyn copy
```

В установленном SDK оба исходника лежат в `share/syntrel/examples/portable`.
Сборка поддерживает консоль, файлы, TCP, группы задач, лимиты и диагностику
с координатами исходника. Для подключения собственного линкера используйте
`syntrel emit-process main.lsyn program.o linux-mipsle`. Отдельные функции
для вызова из C собираются через `emit-object` по инструкции ниже.

Для `build --target` пока недоступен режим `--session`. Общий счётчик
соединений через SYNTREL_LISTEN_GROUP_FD требует атомарных операций над
64 битами без блокировок. На MIPS32 используйте обычный слушающий сокет
без этого дополнительного параметра.

Для проверки на машине с Zig, Python 3 и QEMU user mode из репозитория
запустите

```sh
sh compiler/run-linux-check.sh syntrel linux-mipsle qemu-mipsel
```

Для запуска на собственной архитектуре Linux опустите последний аргумент.
Сценарий проверяет обмен по TCP, замену файлов, параллельное чтение,
отмену задач, запуск дочерних программ и диагностику при исчерпании
бюджета шагов. Эмуляция не проверяет конкретную прошивку Keenetic.

### Дочерние процессы на Linux

На всех 13 профилях Linux можно передавать внешней программе аргументы
и двоичный ввод через `process.capture` или соединить несколько команд
через `process.pipeline`. В [примере](../working/stream_count.lsyn) первая
команда выводит строку, а вторая считает байты.

```sh
syntrel build --target linux-mipsle examples/working/stream_count.lsyn count
qemu-mipsel ./count /bin/echo Syntrel
# 8
```

В SDK исходник лежит в `share/syntrel/examples/portable/stream_count.lsyn`.
На совместимом устройстве выполните `./count /bin/echo Syntrel`.
Восемь байт включают перевод строки. Примеру нужны /bin/echo и /usr/bin/wc
на машине запуска. Если на роутере команды расположены иначе, замените пути.
Оболочка и поиск по PATH не используются.

При старте программа помечает унаследованные дескрипторы для закрытия
при запуске дочерних программ. На старых ядрах для этого нужен доступ
к /proc/self/fd. Если ни один способ изоляции не сработал, вызов возвращает
ошибку Unavailable. Для ограничения времени ожидания задайте `timeout_ms`.
Лимит размера одного потока задаётся при сборке через `--blob-bytes`,
общий бюджет попыток запуска — через `--process-attempts`.

### Дробные числа на Linux

Используйте Float[32] и Float[64] на всех 13 профилях Linux. На MIPS32r2
компилятор выбирает программную арифметику. Аппаратный FPU не требуется.
Из корня репозитория соберите [калькулятор](../working/average_cli.lsyn)
и запустите его через QEMU.

```sh
syntrel build --target linux-mipsle examples/working/average_cli.lsyn average
qemu-mipsel ./average 1.25 2.5
# Average: 1.875
```

В установленном SDK оба файла, average_cli.lsyn и floating.lsyn,
лежат в `share/syntrel/examples/portable`. На совместимой Linux-системе
запускайте статический файл напрямую, например `./average 1.25 2.5`.
Для вызова из C проверьте отчёт `emit-object --report`. Если в нём
указан runtime float, подключите через CMake `Syntrel::Float`.

### Проверка приложений и вызовов из C на Linux

Для каждой архитектуры выполните обе проверки. Первая запускает приложения.
Вторая проверяет вызов из C, переполнение Int[32], среднее двух Float[64] и разбор WebSocket из Edge.
Понадобятся Zig и эмулятор соответствующей архитектуры. Профиль появляется
в `syntrel targets`, если LLVM при сборке компилятора содержит нужный бэкенд.

```sh
sh compiler/run-linux-check.sh syntrel linux-riscv64 qemu-riscv64
sh compiler/run-linux-abi-check.sh syntrel linux-riscv64 qemu-riscv64
```

Для другой архитектуры замените два последних аргумента значениями из
первого и третьего столбцов таблицы выше.
Оба сценария можно запускать на целевой машине без аргумента QEMU.

## Приложения для OpenBSD x64

На машине сборки нужны clang++ и ld.lld в PATH. Подготовьте отдельный
каталог с заголовками, стартовыми объектами и статическими библиотеками
целевой системы. Проверено с наборами base79.tgz и comp79.tgz из одного
выпуска OpenBSD 7.9 для amd64. Распакуйте в него usr/include и usr/lib
из обоих наборов. Переменная OPENBSD_SYSROOT должна указывать на каталог,
содержащий usr.

Из корня репозитория выполните

```sh
export OPENBSD_SYSROOT="$HOME/sysroots/openbsd79-amd64"
syntrel build --target openbsd-x64 examples/kv/src/main.lsyn kv
```

Перенесите файл kv на OpenBSD amd64 и запустите в пустом рабочем каталоге.

```sh
./kv store put city Moscow
./kv store get city
```

Ожидаемый ответ — Moscow. Приложение скомпоновано статически.

Для чисел Float[32] и Float[64] используйте тот же профиль. Например,
соберите калькулятор на машине с компилятором.

```sh
syntrel build --target openbsd-x64 examples/working/average_cli.lsyn average
```

Перенесите average на OpenBSD amd64 и запустите `./average 1.25 2.5`.
Ожидаемый вывод — `Average: 1.875`. В установленном SDK файл average_cli.lsyn
и его зависимость floating.lsyn лежат в `share/syntrel/examples/portable`.

Для сборки полного набора примеров на машине с компилятором выполните

```sh
sh compiler/build-openbsd-process.sh syntrel out-openbsd
```

Перенесите каталог out-openbsd на OpenBSD с работающим интерфейсом lo0.
Внутри каталога выполните `sh test.sh`. Проверяются преобразование дробных
чисел в текст и обратно, рабочие потоки, большие целые, ограничение стека,
восстановление журнала KV и локальный
TCP. В конце тест запускает Edge и проверяет его ответы с помощью
[клиента на Syntrel](../edge/http/reference/client.lsyn). Числа клиента
в эмуляторе зависят от скорости эмуляции.

Проверка выполнена в установочной среде OpenBSD 7.9 amd64 под QEMU.
Для сборки с `--target` остаются ограничения на захват вывода дочерних
процессов и режим `--session`.

## Объекты для BSD

Для вызова из C доступны `emit-object` и `emit-entry`. Команды
`emit-process` и `build --target` в семействе BSD доступны только для openbsd-x64. Список
зависит от установленных модулей LLVM. Проверьте его через `syntrel targets`.

| Система | Профили |
|---|---|
| DragonFly BSD | dragonfly-x64 |
| FreeBSD | freebsd-386, freebsd-x64, freebsd-arm, freebsd-arm64 |
| NetBSD | netbsd-386, netbsd-x64, netbsd-arm, netbsd-arm64 |
| OpenBSD | openbsd-386, openbsd-x64, openbsd-arm, openbsd-arm64, openbsd-ppc64, openbsd-riscv64 |

Из корня репозитория соберите функцию сложения для OpenBSD x64.

```sh
syntrel emit-object examples/working/fixed_add.lsyn add add.o openbsd-x64 --report
```

Перенесите add.o, examples/portable/driver.c и каталог compiler/include
на целевую систему. Рядом с add.o должны находиться driver.c и каталог
include с подкаталогом lang.

```sh
cc -Iinclude driver.c add.o -o check
./check
```

Ожидаемый вывод — `42, checked overflow`. Для проверки разбора WebSocket
на машине сборки с Clang и LLD задайте OPENBSD_SYSROOT. В каталоге должны
быть заголовки, стартовые объекты и статические библиотеки из base79.tgz
и comp79.tgz одной версии OpenBSD amd64.

```sh
sh compiler/build-openbsd-check.sh syntrel "$OPENBSD_SYSROOT" out-openbsd
```

Запустите check, frame и check_float из out-openbsd в OpenBSD x64.
Второй пример проверяет полезную нагрузку Hello, обрезанный кадр,
недопустимый флаг и лимиты памяти. Третий вызывает функцию average
из C с изменённым режимом округления и проверяет восстановление настроек
потока. Все три программы проверены в OpenBSD 7.9 под QEMU.

Для сверки заголовков ELF и частичной компоновки всех доступных профилей
без системных библиотек BSD используйте Clang и ld.lld из PATH.

```sh
python3 compiler/tests/bsd_abi.py syntrel
```

С параметром `--linux-probes out-abi` сценарий также подключает стартовый
код Linux через Zig. Полученные программы можно запускать под QEMU user
mode для соответствующей архитектуры. Эта проверка охватывает соглашение
вызова C и вычисления без системных вызовов BSD.

## 1. Выберите пути

Из корня репозитория в shell задайте переменные.

```sh
syn=./build-lsyn/compiler/syntrel
src=examples/working/fixed_add.lsyn
driver=examples/portable/driver.c
inc=compiler/include
```

Для установленного SDK задайте SDK равным пути установки и используйте его файлы.

```sh
syn="$SDK/bin/syntrel"
src="$SDK/share/syntrel/examples/portable/fixed_add.lsyn"
driver="$SDK/share/syntrel/examples/portable/driver.c"
inc="$SDK/include"
```

## 2. Проверьте функцию локально на macOS или Linux

```sh
out=$(mktemp -d)
"$syn" emit-object "$src" add "$out/add.o" --report
cc -I"$inc" "$driver" "$out/add.o" -o "$out/check"
"$out/check"
```

Ожидаемый вывод драйвера — `42, checked overflow`.

## 3. Соберите объекты для других систем

```sh
"$syn" targets
"$syn" emit-object "$src" add "$out/win.obj" windows-x64-gnu --report
"$syn" emit-object "$src" add "$out/android.o" android-arm64 --report
"$syn" emit-object "$src" add "$out/ios.o" ios-arm64 --report
"$syn" emit-object "$src" add "$out/sim.o" ios-simulator-arm64 --report
```

Вместо имени можно передать тройку LLVM из второго столбца. Для функции с
`@entry` используйте `emit-entry <файл> <объект> [цель] [--export метка] [--report]`.
В отчёте TSV указаны цель, имя точки входа C и размер файла. Строки
`runtime` обозначают подсистемы Syntrel, а `undefined` перечисляют внешние
символы из объекта, включая возможные вызовы системных библиотек.
Для add не нужны дополнительные библиотеки Syntrel. Для кода с Bytes,
списками или вводом-выводом проверьте наличие совместимой среды выполнения
на целевой системе до подключения объекта.

### Имена экспортируемых функций (ADR 1069)

Для одного объекта достаточно обычного `emit-object`. Если в одной программе
нужны несколько функций, задайте каждой свою метку через `--export`.
Например, из корня репозитория можно собрать два объекта для хоста.

```sh
out=$(mktemp -d)
syntrel emit-object examples/working/fixed_add.lsyn add "$out/add.o" --export sum --report
syntrel emit-object examples/kernel/riscv64/pages.lsyn frame "$out/page.o" --export page --report
```

В C вызывайте `syntrel_entry_as_sum` и `syntrel_entry_as_page`.
У обеих функций прототип `syntrel_entry` из [native_abi.h](../../compiler/include/lang/native_abi.h).
Первая принимает два `Int[32]` и возвращает `Int[32]`, вторая принимает
и возвращает `UInt[64]`. При передаче аргументов соблюдайте упаковку ABI.

Метка начинается с латинской буквы и может содержать латинские буквы,
цифры и подчёркивания. Регистр важен. Параметр доступен и в `emit-entry`.
Без него имена и формат отчёта сохраняются. С меткой поле `entry` содержит
имя для C, а поле `abi` указывает исходный прототип. Например, для функции
с `Int` произвольной точности метка `sum` может дать `syntrel_entry_big_as_sum`
с ABI `syntrel_entry_big`. Смена семейства ABI меняет имя. При изменении
типов внутри одного семейства нужно самостоятельно сверить упаковку данных.

[Пример для RISC-V](../kernel/riscv64/README.md) связывает обычную точку
входа и именованный обработчик исключений в одном ELF.

## 4. Скомпонуйте нужный вариант

Выполняйте только команды для имеющихся инструментов. Для Windows здесь
используется MinGW, для Android укажите в NDK_BIN каталог bin с компиляторами NDK.

```sh
x86_64-w64-mingw32-gcc -I"$inc" "$driver" "$out/win.obj" -o "$out/check.exe"
"$NDK_BIN/aarch64-linux-android24-clang" -I"$inc" "$driver" "$out/android.o" -o "$out/check-android"
```

На Mac с Xcode для iPhone и симулятора ARM64 нужны разные объекты.
Последняя команда рассчитана на уже запущенный симулятор.

```sh
xcrun --sdk iphoneos clang -target arm64-apple-ios15.0 -I"$inc" "$driver" "$out/ios.o" -o "$out/check-ios"
xcrun --sdk iphonesimulator clang -target arm64-apple-ios15.0-simulator -I"$inc" "$driver" "$out/sim.o" -o "$out/check-sim"
xcrun simctl spawn booted "$out/check-sim"
```

Драйвер служит для проверки компоновки и ABI. Для мобильного приложения
подключите объект к нативному проекту с собственной точкой входа. Пример
не создаёт интерфейс, пакет приложения или подпись для устройства.

## 5. Проверьте разбор WebSocket из Edge

Пакет исходников Syntrel::Values собирает статическую библиотеку из тех же
реализаций Int, Bytes, Text и List, которые использует основной компилятор.
На целевой платформе нужны C++20 и стандартная библиотека C++. LLVM для
этого шага не требуется. В проекте CMake можно подключить каталог
`compiler/portable` через `add_subdirectory` и связать приложение с
`Syntrel::Values`. Перед этим проверьте строки runtime в отчёте. В комплект
входят bigint, blob и list. Отдельная цель `Syntrel::Float` подключает
операции над Float по требованию. Если в отчёте есть `runtime tasks`, для
вычислительных задач подключите `Syntrel::Tasks`. Эта цель включает
`Syntrel::Values` и библиотеку потоков. Для своего приложения задайте
`-DSYNTREL_TASKS=ON` при конфигурации CMake. Ввод-вывод собирается отдельно.

Из корня репозитория задайте `base=.`. Для установленного SDK задайте
`base="$SDK/share/syntrel"`. Используйте переменные syn и out из шагов 1 и 2.

```sh
probe="$base/examples/edge/http/websocket/portable.lsyn"
"$syn" emit-object "$probe" inspect "$out/frame.o" --report
cmake -S "$base/compiler/portable" -B "$out/test" -DSYNTREL_FRAME_OBJECT="$out/frame.o"
cmake --build "$out/test"
"$out/test/check_frame"
```

Драйвер разбирает маскированный кадр с текстом Hello, проверяет каждый
неполный префикс, зарезервированный бит, неверный размер входа, лимит
памяти и атомарность записи при нехватке места. При кросс-компиляции
выбирайте одинаковую архитектуру для объекта и CMake. Например, для
Android укажите в NDK корень установленного Android NDK.

```sh
"$syn" emit-object "$probe" inspect "$out/frame-android.o" android-arm64 --report
cmake -S "$base/compiler/portable" -B "$out/android-build" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DANDROID_STL=c++_static \
    -DSYNTREL_FRAME_OBJECT="$out/frame-android.o"
cmake --build "$out/android-build"
```

## 6. Проверьте Linux MIPS для роутеров

Если LLVM собран с Mips, в `syntrel targets` появятся `linux-mipsle`
(little-endian, имя LLVM mipsel) и `linux-mips` (big-endian).
Оба варианта используют MIPS32r2, ABI O32 и soft-float. Начните с функции
фиксированной ширины без зависимостей от runtime, как в первом шаге.

```sh
"$syn" emit-object "$src" add "$out/router.o" linux-mipsle --report
```

В репозитории есть автономная проверка для обеих целей. Нужны Clang с MIPS,
ld.lld, qemu-mips и qemu-mipsel. Пути можно указать через переменные
CLANG, LD_LLD, QEMU_MIPS и QEMU_MIPSEL.

```sh
sh examples/portable/mips/check.sh "$syn"
```

Сценарий собирает статические Linux ELF без libc во временном каталоге,
запускает их в QEMU и проверяет код завершения. Проба проверяет сумму,
переполнение, номер места ошибки, невыровненные буферы и старшие биты
размеров. Вторая функция переставляет поля UInt[16] и UInt[24] и проверяет
перенос между байтами. Данные в буферах всегда little-endian. Код ошибки и номер места
передаются по правилам C целевой платформы.

Для Keenetic проверьте архитектуру конкретного устройства, набор инструкций,
порядок байтов, ABI и возможность запуска собственных программ в прошивке.
Проверка в QEMU не подтверждает совместимость с конкретной моделью.

### Проверьте передачу данных в задачи на MIPS

Используйте переменные `syn`, `out` и `base` из предыдущих шагов.
Для примера нужны Zig, CMake и QEMU. Параметр `SYNTREL_TASK_OBJECT`
подключает поддержку потоков для этого примера автоматически.

```sh
kit="$base/compiler/portable"
trial="$base/compiler/tests/fixtures/task_borrow.lsyn"
if [ ! -f "$trial" ]; then trial="$base/examples/portable/task_borrow.lsyn"; fi
for target in linux-mips linux-mipsle; do
    "$syn" emit-object "$trial" trial "$out/$target-trial.o" "$target" --report
    cmake -S "$kit" -B "$out/$target-tasks" \
        -DCMAKE_TOOLCHAIN_FILE="$(cd "$kit" && pwd)/mips.cmake" \
        -DSYNTREL_TARGET="$target" -DCMAKE_BUILD_TYPE=MinSizeRel \
        -DCMAKE_EXE_LINKER_FLAGS_MINSIZEREL=-s \
        -DSYNTREL_TASK_OBJECT="$out/$target-trial.o"
    cmake --build "$out/$target-tasks"
    case "$target" in
        linux-mips) qemu-mips "$out/$target-tasks/check_task_borrow" ;;
        linux-mipsle) qemu-mipsel "$out/$target-tasks/check_task_borrow" ;;
    esac
done
```

Драйвер вызывает функцию `trial` из C, проверяет успешный и досрочный
выход из группы задач, нехватку памяти и повторный вызов после ошибки.
При успехе программа завершается с кодом 0 без вывода.

### Соберите парсер Edge для MIPS

Для Int, Text, Bytes и List используйте Syntrel::Values. В SDK есть
файл настроек CMake для статической сборки O32 soft-float через Zig и
musl. Проверено с Zig 0.16.0. Zig нужен на машине сборки. На целевой
стороне программа запускается без установки Zig и C++ библиотек.

Используйте переменные из шагов 1, 2 и 5. Выберите `linux-mipsle` для
little-endian или `linux-mips` для big-endian. Для каждой цели создавайте
свой каталог сборки.

```sh
target=linux-mipsle
kit="$base/compiler/portable"
"$syn" emit-object "$probe" inspect "$out/$target.o" "$target" --report
cmake -S "$kit" -B "$out/$target" \
    -DCMAKE_TOOLCHAIN_FILE="$(cd "$kit" && pwd)/mips.cmake" \
    -DSYNTREL_TARGET="$target" -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DCMAKE_EXE_LINKER_FLAGS_MINSIZEREL=-s \
    -DSYNTREL_FRAME_OBJECT="$out/$target.o"
cmake --build "$out/$target"
case "$target" in
    linux-mipsle) qemu-mipsel "$out/$target/check_frame" ;;
    linux-mips) qemu-mips "$out/$target/check_frame" ;;
esac
```

Чтобы проверить также арифметику из C, перед вызовом CMake выполните
`"$syn" emit-object examples/working/floating.lsyn average "$out/average.o" "$target"`
и добавьте в параметры CMake `-DSYNTREL_FLOAT_OBJECT="$out/average.o"`.
Запустите `check_float` тем же эмулятором, что и `check_frame`. При успехе
программа завершается с кодом 0. Без параметров объектов собирается только
библиотека Syntrel::Values. Для проверки обеих
целей из репозитория запустите `sh compiler/run-mips-check.sh "$syn"`.
Сценарий использует zig, qemu-mips и qemu-mipsel. Можно указать абсолютные
пути через ZIG, QEMU_MIPS и QEMU_MIPSEL. Кроме кадра Edge он проверяет
десятичный текст, переходы между UInt[24] и Int, диапазоны, выдачу списка
в буфер, поиск по блокам байтов и три набора тестов runtime.

Этот пример разбирает уже полученные данные в памяти. Для работы
с сокетами и файлами используйте сборку целого приложения через
[build --target](#статическое-приложение-для-linux).

## 7. Запустите разбор WebSocket на ARMv7

При наличии ARM в LLVM доступны `linux-arm` (ARMv7-A, GNU hard-float) и
`android-arm` (armeabi-v7a, API 24). Обе цели используют VFPv3-D16.
Различия в соглашениях о вызовах требуют отдельного объекта для каждой ОС.

Из корня репозитория выполните следующие команды. Вторая команда требует
Linux с arm-linux-gnueabihf-gcc, arm-linux-gnueabihf-g++, статическими
библиотеками и qemu-arm. Для нестандартных путей задайте ARM_CC, ARM_CXX
и QEMU_ARM. Объект можно передать на машину с этими инструментами отдельно.

```sh
"$syn" emit-object examples/edge/http/websocket/portable.lsyn inspect "$out/frame-arm.o" linux-arm --report
sh compiler/run-arm-check.sh "$out/frame-arm.o"
```

Сценарий запускает в QEMU разбор кадра Edge и тесты runtime для Int, Text,
Bytes и List. Входные размеры ABI остаются 64-битными. Длина входа или
ёмкость выхода, превышающая UINT32_MAX, возвращает SYNTREL_BAD_ARGUMENT
до чтения данных. Для одного значения Bytes или Text допустим лимит до
2 147 483 646 байт. Реальное выделение памяти зависит от устройства.

Для Android повторите шаг 5 с отдельным каталогом сборки и ABI armeabi-v7a.

```sh
"$syn" emit-object "$probe" inspect "$out/frame-armv7.o" android-arm --report
cmake -S "$base/compiler/portable" -B "$out/android-arm" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=armeabi-v7a -DANDROID_PLATFORM=android-24 -DANDROID_STL=c++_static \
    -DSYNTREL_FRAME_OBJECT="$out/frame-armv7.o"
cmake --build "$out/android-arm"
```

## Сравнение с перечнем платформ Go

Из корня репозитория запустите `python3 compiler/compare-go-targets.py "$syn"`.
Скрипт получает локальный список `go tool dist list` и компилирует add на
каждой доступной цели Syntrel. Он считает каждую пару ОС и архитектуры один
раз, включая варианты для симулятора. Прочерк означает отсутствие профиля.
Go нужен только для этого сравнения. Отдельно проверяйте компоновку, запуск
и библиотеки, необходимые конкретному приложению.

## WebAssembly для JavaScript и WASI

Проверьте, что `syntrel targets` показывает `js-wasm` и `wasip1-wasm`.
Для них нужен LLVM с WebAssembly. Из корня репозитория выполните
следующие шаги с Zig, Node.js и Wasmtime.

### 1. Вызов из JavaScript

```sh
syntrel emit-object examples/working/fixed_add.lsyn add add.o js-wasm --report
zig wasm-ld --no-entry --export=syntrel_entry --export-memory --export=__heap_base \
    add.o -o add.wasm
node examples/portable/wasm.mjs add.wasm
```

Первая команда создаёт объект для линковщика. Вторая собирает модуль без
импортов. [Пример](wasm.mjs) записывает два числа в память и получает 42.
Далее он проверяет переполнение, лимиты шагов и глубины вызова, длины
буферов и повторный вызов после ошибки. Смещения в памяти передаются как
Number, длины и лимиты как BigInt. Хост отвечает за допустимые адреса
и размеры областей памяти. Этот пример использует свободное место от
`__heap_base` в модуле без динамического распределения памяти.

### 2. Запуск через WASI Preview 1

```sh
syntrel emit-object examples/working/fixed_add.lsyn add add-wasi.o wasip1-wasm
zig cc -target wasm32-wasi -Os -Icompiler/include examples/portable/driver.c \
    add-wasi.o -o add-wasi.wasm
wasmtime add-wasi.wasm
```

Здесь точку входа предоставляет драйвер C. Ожидается `42, checked overflow`.
В установленном SDK все три файла примера находятся в
`share/syntrel/examples/portable`, заголовки в `include`.

Для проверки обоих вариантов и функции HTTP/2 из Edge одной командой
запустите `compiler/run-wasm-abi-check.sh build-lsyn/compiler/syntrel`.
Оба профиля поддерживают выдачу объектов через emit-object и emit-entry.
Самостоятельные процессы через build пока недоступны. Для функций с
дополнительными библиотеками смотрите зависимости в выводе --report.

## illumos и Solaris x64

Для вызова из C используйте `illumos-x64` или `solaris-x64`.
Оба профиля выпускают ELF64 для AMD64 с меткой ОС Solaris.
Из корня репозитория выполните

```sh
syntrel emit-object examples/working/fixed_add.lsyn add add.o illumos-x64 --report
```

Перенесите add.o, examples/portable/driver.c и каталог compiler/include
на целевую систему. Для компилятора C с поддержкой -m64 выполните

```sh
cc -m64 -Iinclude driver.c add.o -o check
./check
```

Если есть только библиотека libc.so.1 целевой системы, можно собрать
два теста на машине разработчика с clang и ld.lld. Укажите путь к копии
64-битной библиотеки из /lib/amd64. Для OmniOS из корня репозитория выполните

```sh
compiler/build-sunos-check.sh build-lsyn/compiler/syntrel illumos-x64 /path/to/libc.so.1 out
```

Скопируйте файлы из out в OmniOS и запустите `./add && ./overhead && echo OK`.
Тесты возвращают 0 при успехе. Первый проверяет сложение и переполнение,
второй перебирает 768 комбинаций типа кадра и флагов для функции HTTP/2
из Edge. Этот путь проверен в OmniOS r151060 под QEMU. В Oracle Solaris
пока проверена только кросс-компиляция объектов и их частичная линковка
с кодом на C. Команда build для этих ОС пока недоступна.

## AIX на PowerPC 64

Если в LLVM включён PowerPC, профиль `aix-ppc64` доступен для
emit-object и emit-entry. Соберите функцию сложения и посмотрите символы

```sh
syntrel emit-object examples/working/fixed_add.lsyn add add.o aix-ppc64 --report
llvm-readobj --file-headers --symbols --relocations add.o
```

В XCOFF64 символ `.syntrel_entry` указывает на код, а `syntrel_entry`
на дескриптор функции. Профиль рассчитан на AIX 7.2 и POWER7 с порядком
байтов big-endian. Входные и выходные буферы Syntrel сохраняют порядок
little-endian.

### Проверка инструкций без машины с AIX

Нужны Clang с PowerPC, ld.lld, Python 3 и пользовательский эмулятор
qemu-ppc64 для Linux. Из корня репозитория выполните

```sh
python3 -B compiler/tests/aix_execution.py build-lsyn/compiler/syntrel out
qemu-ppc64 -cpu POWER7 out/add && qemu-ppc64 -cpu POWER7 out/overhead && echo OK
```

Сценарий берёт машинный код из объектов AIX с двух сторон вызова,
связывает прямые вызовы и добавляет оболочку Linux для возврата кода
завершения. Полученные тестовые файлы предназначены для Linux PPC64.
Проверяются сложение с переполнением и расчёт размера полей HTTP/2 в Edge.
Линковку и загрузку на самой AIX ещё предстоит проверить.

## Сборка для Plan 9

Для программы с вычислениями фиксированной разрядности достаточно
`syntrel`, `clang` и `ld.lld` в PATH. Сначала сохраните в count.lsyn

```lsyn
@entry
function main() -> ExitStatus:
    var n: UInt[8] = 0
    while n < 42:
        n += 1
    return ExitStatus(n)
```

Выберите команду для своей архитектуры

```sh
syntrel build --target plan9-x64 count.lsyn 6.out
syntrel build --target plan9-386 count.lsyn 8.out
syntrel build --target plan9-arm count.lsyn 5.out
```

Перенесите соответствующий файл на целевую систему. Например, на AMD64
запустите в rc

```sh
chmod +x 6.out
./6.out
echo $status
```

В конце статуса будет 42. Пример специально возвращает ненулевой код.
В Plan 9 пустая строка означает успех, а ненулевой ExitStatus передаётся
как десятичный текст. Для проверки лимита соберите тот же пример с
`--steps 1`. Ожидается сообщение `step limit`.

Пока доступны точки входа без аргументов с результатом Unit или ExitStatus.
Используйте функции, которые не требуют отдельных библиотек Syntrel.
Файлы, сеть, задачи, таймеры и трассировка вызовов пока недоступны.
Команды emit-object и emit-entry дают промежуточный ELF для этой сборки.
Для запуска в Plan 9 нужен файл a.out, который создаёт build.

Проверены 9front AMD64 и 386 в QEMU. Для ARMv7 проверено исполнение до
системного вызова exits в Unicorn. Из репозитория с Python и Unicorn 2
можно повторить все 36 проверок

```sh
python3 -B compiler/tests/cli_plan9.py build-lsyn/compiler/syntrel --emulate
```
