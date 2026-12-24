# Упражнения с решениями

[К учебнику](README.md) · [Исходники](examples/)

## Расстояние

В конце `numbers.lang` добавьте функцию с проверяемым обещанием о знаке результата.

```text
function distance(a: Int, b: Int) -> Int:
    ensures result >= 0
    effects []
    if a < b:
        return b - a
    return a - b
```

```sh
new-lang run numbers.lang distance 3 10
new-lang run numbers.lang distance 10 3
new-lang run numbers.lang distance 4 4
```

Ожидаются `7`, `7`, `0`. Условие `ensures` относится к обоим выходам из функции.

## Сумма

В `pipeline.lang` удалите шаг `map`, переименуйте функцию в `positive_sum` и обновите её вызов и подпись результата.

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

В `files.lang` перед циклом добавьте `var skipped = 0`. Внутри цикла замените условие пропуска.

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
new-lang start files.lang test.txt
printf '12\n\nошибка' > test.txt
new-lang start files.lang test.txt
```

Первый запуск должен показать одну пропущенную строку и среднее `8/2`. Второй сообщит об ошибке в строке 3. Счётчик `line_number` должен увеличиваться на каждой строке, включая пропущенные.
