# Контракт запросов Edge

[Профиль HTTP/1.1](request.lsyn) написан на Syntrel. [Готовый парсер](../../src/http1_request.lsyn) входит в исходники. При обычной сборке ничего генерировать не нужно.

## Как изменить правила

В [request.lsyn](request.lsyn) достаточно заменить объявление `REQUEST`. Например, этот профиль требует одно поле X-Id и запрещает повторять X-Trace.

```lsyn
module request
from profile import http1, Header, Rule

public const REQUEST = http1(headers = [
    Header("X-Id", Rule.RequiredOnce),
    Header("X-Trace", Rule.Unique)])
```

[Функция http1](profile.lsyn) добавляет обязательные правила. Запрос должен содержать один Host. Connection учитывает токен close. Профиль предназначен для запросов без тела, поэтому Transfer-Encoding и Content-Length отклоняются, включая нулевую длину. Повторно объявлять эти поля нельзя.

| Правило | Допустимое число вхождений |
| --- | --- |
| `Rule.Allow` | Любое |
| `Rule.Unique` | 0 или 1 |
| `Rule.RequiredOnce` | 1 |
| `Rule.Reject` | 0 |

Имена содержат латинские буквы ASCII, цифры и дефис. Регистр не учитывается. Пустое значение считается вхождением. Дополнительные поля не передаются в Request.

## Параметры профиля

Вызов `http1()` использует следующие значения по умолчанию.

- `target = Target.OriginOrAbsolute` принимает путь от корня и полный адрес со схемой http. При полном адресе сайт выбирается по строке запроса. Для приёма только путей от корня задайте `Target.Origin`.
- `max_header_bytes = 16384` включает строку запроса и завершающее `\r\n\r\n`. Допустимы значения от 5 до 16 384 байт.
- `unknown_headers = Unknown.Validate` разрешает прочие синтаксически корректные поля. Для закрытого списка используйте `Unknown.Reject`.

## Генерация и проверка

Из корня репозитория выведите результат на экран, затем обновите модуль и проверьте его.

```sh
build-lsyn/compiler/syntrel start examples/edge/http/contract/generate.lsyn
SYNTREL=build-lsyn/compiler/syntrel examples/edge/http/contract/regenerate.sh
python3 -B examples/edge/http/contract/test.py build-lsyn/compiler/syntrel
```

В установленном SDK работайте с копией каталога `share/syntrel/examples`. Запускайте команды из родительского каталога копии, заменив `build-lsyn/compiler/syntrel` на `syntrel`. При ошибке [скрипт](regenerate.sh) оставляет действующий модуль на месте. После изменения обязательных полей адаптируйте тестовые запросы.

[Генератор](generate.lsyn) загружает профиль при компиляции. После изменения профиля пересоберите генератор или воспользуйтесь скриптом. Для совместимости с прежними профилями можно передать путь к собственному JSON-файлу единственным аргументом. [Адаптер](legacy.lsyn) преобразует его в те же типы. Для штатного профиля аргумент не требуется.
