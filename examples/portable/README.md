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
