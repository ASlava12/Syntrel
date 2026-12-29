# Упражнения с решениями

[К учебнику](README.md) · [Исходники](examples/)

## Расстояние

В конце `numbers.lsyn` добавьте функцию с двумя условиями для результата.

```text
function distance(a: Int, b: Int) -> Int:
    ensures result >= 0
    ensures result == a - b or result == b - a
    effects []
    if a < b:
        return b - a
    return a - b
```

```sh
syntrel run numbers.lsyn distance 3 10
syntrel run numbers.lsyn distance 10 3
syntrel run numbers.lsyn distance 4 4
syntrel prove numbers.lsyn distance
```

Ожидаются `7`, `7`, `0` и `PROVED`. При любом порядке аргументов
результат должен быть неотрицательным и совпадать с одной из двух
разностей. Вместе эти условия однозначно задают расстояние.

Для эксперимента замените оба возврата на `return 0`. Команда `prove`
найдёт контрпример для второго условия. Уберите это условие и повторите
проверку. Теперь вы получите `PROVED`, поскольку ноль действительно
неотрицателен. Верните оба условия и исходную реализацию.

## Сумма

В `pipeline.lsyn` удалите шаг `map`, переименуйте функцию в `positive_sum` и обновите её вызов и подпись результата.

```text
function positive_sum(values: List[Int]) -> Int:
    return (
        values
        |> list.filter(it, n => n > 0)
        |> list.fold(it, 0, (total, n) => total + n)
    )
```

Для `[3, -2, 4]` получится `7`. Для `[-1, -3]` останется начальная сумма `0`, поскольку после фильтрации нет элементов.

## Пустые строки

В `files.lsyn` перед циклом добавьте `var skipped = 0`. Внутри цикла замените условие пропуска.

```text
        if raw.is_empty():
            skipped += 1
            continue
```

После цикла перед выводом среднего добавьте строку с тем же отступом, что у самого цикла.

```text
    console.write_line(f"Пропущено: {skipped}")?
```

```sh
printf '12\n   \n-4' > test.txt
syntrel start files.lsyn test.txt
printf '12\n\nошибка' > test.txt
syntrel start files.lsyn test.txt
```

Первый запуск должен показать одну пропущенную строку и среднее `8/2`. Второй сообщит об ошибке в строке 3. Счётчик `line_number` должен увеличиваться на каждой строке, включая пропущенные.

## Второе число после заголовка

Сделайте копию [first_number.lsyn](examples/first_number.lsyn) с именем `second_number.lsyn`. Найдите второе целое число после строки `data`. Повторяющиеся числа тоже учитываются. Попробуйте обойтись без списка и счётчика.

```sh
printf '10\ndata\nнет\n5\n?\n-2\n9\n' | syntrel start second_number.lsyn
printf 'data\n7\n7\n' | syntrel start second_number.lsyn
printf 'data\n5\nнет\n' | syntrel start second_number.lsyn
```

Должны получиться `-2`, `7` и «Нет числа».

### Решение

Добавьте функцию после импорта.

```text
function parse_line(line: Text) -> Option[Int]:
    return numbers.parse_int(text.trim(line)).ok()
```

Замените строку `return reader.find_map(...)` в теле условия на две строки с дополнительным уровнем вложенности для `return`.

```text
            if case Some(_) = reader.find_map(inout rows, parse_line)?:
                return reader.find_map(inout rows, parse_line)
```

Первый поиск потребляет найденное число. Второй начинается со следующей строки. Если первый поиск уже дошёл до конца потока, условие не выполняется и функция возвращает `Ok(None)`.

## Первое предупреждение

Скопируйте [first_error.lsyn](examples/first_error.lsyn) в `first_warning.lsyn`.
Ищите строки с префиксом `WARN `. Представьте, что первая строка фрагмента
имеет номер 50 в исходном журнале. Если предупреждений нет, напечатайте
«Предупреждений нет».

```sh
printf 'INFO WARN тест\n\nWARN мало места\nWARN повтор\n' | syntrel start first_warning.lsyn
printf 'INFO готово\n' | syntrel start first_warning.lsyn
```

Первый запуск должен напечатать `52: WARN мало места`, второй — `Предупреждений нет`.
В первой строке слово `WARN` находится в середине сообщения.
