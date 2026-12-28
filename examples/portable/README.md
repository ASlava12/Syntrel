# Одна функция для пяти ОС

Функция add складывает два Int[32]. Драйвер на C вызывает её дважды через
lang/native_abi.h. Сначала он проверяет, что 20 + 22 даёт 42. Затем прибавляет
22 к максимальному Int[32] и проверяет код переполнения, место ошибки и
сохранность предыдущего результата.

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
`@entry` используйте `emit-entry <файл> <объект> [цель] [--report]`.
В отчёте TSV указаны цель, имя точки входа C и размер файла. Строки
`runtime` обозначают подсистемы Syntrel, а `undefined` перечисляют внешние
символы из объекта, включая возможные вызовы системных библиотек.
Для add не нужны дополнительные библиотеки Syntrel. Для кода с Bytes,
списками или вводом-выводом проверьте наличие совместимой среды выполнения
на целевой системе до подключения объекта.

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
входят bigint, blob и list. Ввод-вывод, задачи и float в него не входят.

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
