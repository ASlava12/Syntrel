# Протоколы в Syntrel

Здесь собраны работающие описания отдельных частей стандартов. У каждого примера есть граница применимости. Чтение корректного заголовка само по себе не подтверждает корректность следующего за ним сообщения или всей сессии.

| Стандарт | Что можно прочитать и записать | Что остаётся за пределами примера |
| --- | --- | --- |
| [Ethernet II](https://www.rfc-editor.org/rfc/rfc2464.html#section-3) и [VLAN](https://www.iana.org/assignments/ieee-802-numbers/) | [Заголовок Ethernet](ethernet.lsyn), [VLAN и QinQ с ARP и FCS](ethernet_check.lsyn). [Сборка кадра](lan.lsyn) с автоматическим дополнением, разбор ARP, IPv4 и IPv6, проверка CRC-32 | Кадры с полем длины IEEE 802.3, нестандартные TPID, преамбула, определение наличия FCS, проверка MTU |
| [ARP, RFC 826](https://www.rfc-editor.org/rfc/rfc826.html) | [Пакет ARP](arp.lsyn) с двумя общими длинами адресов. `read_ipv4` проверяет профиль Ethernet/IPv4 и оставляет дополнение канального уровня в буфере | Заголовок Ethernet, передача пакетов и таблица соседей |
| [IPv6, RFC 8200 §3](https://www.rfc-editor.org/rfc/rfc8200.html#section-3) | [Пакет IPv6](ipv6.lsyn) с заголовком 40 байт и проверкой длины данных, [преобразование адресов через std.ip](paths_check.lsyn) | Разбор заголовков расширений, сборка фрагментов, джамбограммы |
| [IPv4, RFC 791 §3.1](https://www.rfc-editor.org/rfc/rfc791.html#section-3.1) | [Пакет](ipv4.lsyn) с переменной длиной заголовка, опциями, проверкой суммы заголовка и [потоковой сборкой фрагментов](ipv4_stream.lsyn) | Интерпретация опций, фоновый таймер и отправка ICMP |
| [UDP, RFC 768](https://www.rfc-editor.org/rfc/rfc768.html) | [Датаграмма](udp.lsyn) с длиной, включающей заголовок, и контрольной суммой для IPv4 и IPv6 | Джамбограммы и туннели IPv6 с отключённой суммой |
| [DHCPv6, RFC 9915 §§8, 9, 21](https://www.rfc-editor.org/rfc/rfc9915.html#section-21) | [Заголовки и опции](dhcpv6.lsyn) Preference, Elapsed Time, Relay Message и Rapid Commit. Остальные опции сохраняются как байты. Декодер снимает оболочки ретрансляции с лимитом глубины | Проверка набора опций для каждого сообщения, восстановление цепочки ретрансляции и состояние аренды |
| [MQTT 5.0, §1.5.5 и §2.1](https://docs.oasis-open.org/mqtt/mqtt/v5.0/os/mqtt-v5.0-os.html) | [Границы пакета](mqtt.lsyn), обязательные флаги, Remaining Length, PINGREQ и PINGRESP | Переменные заголовки, свойства, содержимое PUBLISH и состояние сеанса |
| [HTTP/2, RFC 9113 §4.1](https://www.rfc-editor.org/rfc/rfc9113.html#section-4.1) | [Кадр Edge](../../edge/http/http2/frame.lsyn) с лимитом полезной нагрузки, [SETTINGS и ACK](../../edge/http/http2/settings.lsyn) по [§6.5](https://www.rfc-editor.org/rfc/rfc9113.html#section-6.5), [RST_STREAM, PING, GOAWAY и WINDOW_UPDATE](../../edge/http/http2/control.lsyn), [DATA, HEADERS и CONTINUATION](../../edge/http/http2/fragments.lsyn), [окна отправки ответов](../../edge/http/http2/response.lsyn), [локальный TCP-стенд](../../edge/README.md#http2-на-локальном-сокете), [окна приёма DATA](../../edge/http/http2/incoming.lsyn), [проверка полей запроса и трейлеров](../../edge/http/http2/request.lsyn), [виртуальные хосты Edge](../../edge/README.md#http2-с-маршрутами-edge) | TLS и полная семантика HTTP |
| [HPACK, RFC 7541 §§5–6](https://www.rfc-editor.org/rfc/rfc7541.html#section-5) | [Инструкции Edge](../../edge/http/http2/hpack.lsyn), префиксные целые, [декодер Хаффмана и таблицы](../../edge/http/http2/hpack_decode.lsyn), [автоматический выбор индексов и кодирование Хаффмана](../../edge/http/http2/hpack_encode.lsyn) | Полная проверка семантики HTTP |
| [RTCP, RFC 3550 §6.4](https://www.rfc-editor.org/rfc/rfc3550.html#section-6.4) | [Отдельные отчёты SR и RR](rtcp.lsyn) с блоками статистики и меткой времени NTP | Дополнение, расширения профиля, другие типы пакетов и проверка состава всей датаграммы |
| [RTP, RFC 3550 §5](https://www.rfc-editor.org/rfc/rfc3550.html#section-5) | [Пакет RTP v2](rtp.lsyn), до 15 идентификаторов CSRC, опциональное расширение, полезные данные и дополнение | Декодирование данных конкретных профилей, управление сеансом |
| [NTPv4, RFC 5905 §6–7](https://www.rfc-editor.org/rfc/rfc5905.html#section-7.3) | [Заголовок](ntp.lsyn) в 48 байт с четырьмя метками времени. `read_v4` проверяет версию и режим клиента либо сервера | Расширения, аутентификация, выбор эры и синхронизация часов |
| [DNS, RFC 1035 §4](https://www.rfc-editor.org/rfc/rfc1035.html#section-4), [RFC 4035 §3](https://www.rfc-editor.org/rfc/rfc4035.html#section-3), [RFC 9619](https://www.rfc-editor.org/rfc/rfc9619.html) | [Запросы и ответы QUERY](dns.lsyn), четыре секции, сжатие имён, сообщения в TCP | Другие операции, специальная обработка EDNS, проверка DNSSEC |
| [SOCKS5, RFC 1928 §3](https://www.rfc-editor.org/rfc/rfc1928.html#section-3) | [Приветствие и выбор метода](socks.lsyn). `read_offer` проверяет наличие хотя бы одного метода | Реализация методов, запросы адресов и передача трафика |
| [WebSocket, RFC 6455 §5](https://www.rfc-editor.org/rfc/rfc6455.html#section-5) | [Заголовок](../../edge/http/websocket/wire.lsyn) и [кадры](../../edge/http/websocket/frame.lsyn) без расширений. Чтение маскированных и немаскированных кадров, запись серверных кадров | HTTP Upgrade, сборка сообщений, проверка текста и кодов закрытия |
| [CoAP, RFC 7252 §3.1](https://www.rfc-editor.org/rfc/rfc7252.html#section-3.1), [RFC 8323 §4](https://www.rfc-editor.org/rfc/rfc8323.html#section-4) | [Пакет и опции](../../edge/src/coap.lsyn) с расширениями дельты и длины, CSM, Ping/Pong, GET корня и PUT/GET /value | Блочная передача и расширенные токены |
| [SDP, RFC 8866 §5](https://www.rfc-editor.org/rfc/rfc8866.html#section-5) | [Контракт](sdp_profile.lsyn) и [разбор постоянного сеанса](sdp.lsyn) с аудио и видео RTP/AVP | Расписание, атрибуты кроме rtpmap, другие транспорты, группы портов и согласование кодеков |
| [RTSP 2.0, RFC 7826 §13.1](https://www.rfc-editor.org/rfc/rfc7826.html#section-13.1) | [Контракт строки запроса и полей](rtsp_profile.lsyn) и [разбор OPTIONS](rtsp.lsyn) без тела, CSeq, User-Agent и смещение следующего сообщения | Ответы, сеансы, медиапотоки, тела и остальные методы |
| [HTTP/1.1, RFC 9112](https://www.rfc-editor.org/rfc/rfc9112.html) | [Профиль Edge на Syntrel](../../edge/http/contract/request.lsyn) для запросов без тела и [генератор парсера](../../edge/http/contract/README.md) | Полный HTTP/1.1, тела запросов и проксирование |

## Как проверить

Из корня репозитория запустите

```sh
build-lsyn/compiler/syntrel start examples/protocol/standards/check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/protocol/standards/sizes_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/protocol/standards/ethernet_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/protocol/standards/lan_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/protocol/standards/paths_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/protocol/standards/lengths_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/protocol/standards/mqtt_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/protocol/standards/dhcpv6_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/edge/http/http2/check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/edge/http/http2/settings_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/edge/http/http2/control_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/edge/http/http2/fragments_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/edge/http/http2/hpack_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/edge/http/http2/hpack_decode_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/edge/http/http2/response_check.lsyn | hexdump -C
build-lsyn/compiler/syntrel start examples/edge/http/websocket/check.lsyn
build-lsyn/compiler/syntrel start examples/protocol/standards/rtsp_check.lsyn
ctest --test-dir build-lsyn -R '^cli_(binary_header|dns|fieldgen|edge_contract|edge_http)$' --output-on-failure
```

[Первая программа](check.lsyn) записывает в stdout подряд 48 байт NTP, 12 байт DNS, 4 байта приветствия SOCKS5 и 2 байта выбора метода. Это искусственная последовательность для сверки с [независимой упаковкой](../../../compiler/tests/cli_binary_header.py) на Python. [Вторая программа](sizes_check.lsyn) записывает 14 байт заголовка Ethernet, 28 байт ARP и 34 байта RTP. [Третья программа](paths_check.lsyn) записывает пакет IPv6 длиной 44 байта и два отчёта RTCP длиной 52 и 8 байт. Все проверки используют локальные данные.

## Пример Ethernet с VLAN и QinQ

[Программа](ethernet_check.lsyn) собирает 64 байта из заголовка с двумя тегами, запроса ARP, десяти байтов дополнения и FCS. Полезная нагрузка начинается с позиции 22. Пример работает локально, без сетевого интерфейса.

Вызов `ethernet.scan(data)` распознаёт [C-Tag и S-Tag](https://www.iana.org/assignments/ieee-802-numbers/). При успехе он возвращает `Ok(Some((link, offset)))`. В `link.tags` теги идут от внешнего к внутреннему. В `link.header.ether_type` находится тип полезной нагрузки. Для обычного заголовка без тегов список пуст. Вызов `ethernet.encode(link)` восстанавливает байты заголовка. Низкоуровневый `read_Header` читает только первые 14 байтов и останавливается на первом поле типа.

Для недостающих байтов результатом будет `Ok(None)`. Параметр `max_bytes` ограничивает число байтов заголовка от `start`. Например, 22 байта допускают до двух тегов. Лимит не включает полезную нагрузку. Смещение результата отсчитывается от начала буфера.

Для целого кадра используйте `ethernet.encode_frame(link, payload)`. Функция добавляет нули до 60 байтов с учётом всех тегов. Аргумент `with_fcs = true` добавляет ещё четыре байта контрольной суммы. Преамбула в буфер не входит. [Минимальный размер кадра](https://www.ieee802.org/3/as/public/0501/parsons_1_0501.pdf#page=5) вместе с FCS составляет 64 байта.

Функция `ethernet.decode_frame(data)` принимает ровно один кадр. Границу задаёт вызывающий код. Передайте `with_fcs = true`, если в буфере есть контрольная сумма. При ошибке проверки возвращается `FrameError.BadFcs`. Здесь `max_bytes` ограничивает весь буфер, включая FCS. Поле `body` содержит данные вместе с дополнением.

[Модуль lan](lan.lsyn) разделяет данные и дополнение, используя длину из ARP, IPv4 или IPv6. `lan.decode(data)` возвращает `Option[Datagram]`. Для неизвестного EtherType вариант `Payload.Raw` сохраняет всё тело. Нули в конце полезных данных сохраняются. `lan.encode(datagram)` проверяет соответствие типа данных полю EtherType, сохраняет явное дополнение и при необходимости добавляет нули. Для обоих вызовов доступен параметр `with_fcs`. [Проверка](lan_check.lsyn) охватывает кадры с тегами, нулевые байты на конце IP-пакетов и повторную запись полученных данных.

`ipv4.encode` пересчитывает сумму заголовка вместе с опциями. Функции `ipv4.decode` и `lan.decode` проверяют её и оставляют нагрузку без изменений. Для разбора повреждённого заголовка доступен `ipv4.read_Packet`.

Для чтения пакета по частям достаточно `var frames = ipv4.decoder_Header(max_bytes = 1500)`. В этом примере 1500 байт отведено под тело. Предел заголовка компилятор выводит отдельно. Поле `ihl` занимает четыре бита и задаёт до 15 слов по четыре байта, поэтому вместе с опциями заголовок занимает до 60 байт. [Пример с разрывом перед последним байтом](lengths_check.lsyn) проверяет границы кадра. Для проверки контрольной суммы используйте `ipv4.decode` на полном пакете.

Для сборки одного пакета вызовите `ipv4.reassemble([last, first, middle])`. Передавайте байты IP-пакетов без заголовков и дополнения Ethernet. Порядок произвольный. Одиночный целый пакет тоже допустим. Функция возвращает `Some(packet)` с пересчитанной суммой заголовка. При пропуске, пересечении, повторе или ошибке в заголовке результат равен `None`. Набор формирует вызывающий код. [Пример сборки IPv4 и проверки UDP](reassembly_check.lsyn).

Если пакеты поступают по одному, создайте отдельный сборщик для каждого сетевого контекста. Передавайте ему время в миллисекундах по монотонным часам. [Исполняемый пример](ipv4_stream_check.lsyn) показывает два перемешанных пакета.

```lsyn
from ipv4_stream import assembler

var stream = assembler()
val result = stream.push(raw, now_ms)
```

`Ok(Some(packet))` означает готовый пакет, `Ok(None)` — ожидание следующих частей. Целый пакет проходит сразу. Вызов `push` удаляет просроченные группы. Во время простоя вызывайте `stream.expire(now_ms)`, чтобы освободить память. Он возвращает число удалённых групп в `Ok`.

По умолчанию `assembler(timeout_ms = 60000, max_groups = 64, max_bytes = 1048576)` хранит до 64 незавершённых пакетов. Лимит байтов учитывает заголовки и данные сохранённых фрагментов. Служебные структуры и временные данные при сборке в него не входят. Срок отсчитывается от первого поступления. Методы `pending()` и `buffered_bytes()` возвращают текущие счётчики.

Ошибка `Clock` означает ход времени назад, `Invalid` — некорректный входной пакет. При пересечении или противоречии фрагментов (`Conflict`) и при нехватке места (`Capacity`) сбрасывается только затронутая группа. Последний недостающий фрагмент можно обработать даже при полностью занятом буфере.

В [IPv4](ipv4.lsyn) и [UDP](udp.lsyn) поле с `@frame_length` включает весь заголовок. Вызов `udp.frame_Header(b"test", 12345, 9000, 0)` записывает длину 12 и переданное значение контрольной суммы. Для вычисления суммы используйте `udp.encode_ipv4` или `udp.encode_ipv6` с адресами. [Проверка пределов UDP](udp_limits.lsyn) перебирает все значения двухбайтовой длины на коротком входе.

После сборки всех фрагментов передайте ровно одну датаграмму UDP, адрес источника и конечный адрес назначения в `udp.decode_ipv4` или `udp.decode_ipv6`. Для IPv4 ноль в поле суммы означает отсутствие проверки. В [профиле IPv6](https://www.rfc-editor.org/rfc/rfc8200.html#section-8.1) он запрещён. Функции `udp.encode_ipv4` и `udp.encode_ipv6` всегда вычисляют сумму и передают вычисленный ноль как `0xffff`. [Пример проверки](checksum_check.lsyn).

Если в записи есть [FCS](https://docs.amd.com/r/en-US/pg135-axi-ethernetlite/FCS), передайте в `ethernet.verify_fcs` весь кадр от первого адреса до конца FCS. Для записи `ethernet.append_fcs` принимает кадр с уже добавленным дополнением без FCS. Наличие FCS определяется форматом входных данных. Проверка суммы сама по себе не проверяет структуру кадра.

## Пример SDP

`sdp.read_session(data)` принимает целый буфер с описанием одного сеанса. Профиль требует по порядку версию `v=0`, источник `o=`, непустое название `s=`, необязательную строку `i=`, общий адрес `c=`, время `t=0 0` и от 1 до 64 строк `m=`. Адреса задаются числовыми IPv4 или IPv6, идентификатор и версия источника помещаются в UInt[64]. Текст ограничен печатным ASCII. Проверка структуры сообщения не гарантирует, что адрес пригоден для конкретного транспорта.

У каждого потока могут быть свои `i=` и `c=`, затем до 128 строк [`a=rtpmap:`](https://www.rfc-editor.org/rfc/rfc8866.html#section-6.6). Остальные строки отклоняются. Если `media.connection` пусто, используйте `session.connection`. Тип полезной нагрузки должен присутствовать в текущей строке `m=`. Одному номеру внутри потока соответствует не более одной записи. Профиль принимает в имени кодека латинские буквы, цифры, дефис, точку и подчёркивание. Частота помещается в UInt[32], число каналов аудио в UInt[16]. Поддержка конкретных кодеков не проверяется.

`sdp_line.read_message` возвращает путь и смещение при ошибке структуры. Контракт разбирает имя кодека, частоту и необязательное число каналов. Например, для `L16/0` путь ошибки равен `media.rtpmap.rate`, а смещение указывает на ноль. Проверки принадлежности номера формата потоку, адресов и допустимости числа каналов для типа медиа выполняются в `sdp.read_session`, который возвращает `None` при ошибке.

Для чтения отдельной строки `m=` используйте `sdp.read_media(data, begin)`. Низкоуровневый парсер в сгенерированном модуле теперь называется `sdp_line.parse_line_media`, границы типа медиа исключают префикс `m=`.

[Тест](sdp_check.lsyn) читает две строки из одного буфера и проверяет, в каком списке форматов объявлен тип полезной нагрузки из заголовка RTP. Порядок номеров сохраняется. Профиль примера принимает от 1 до 128 номеров по 1–3 цифры и порт из 1–5 цифр. Это ограничения примера. Каждая строка заканчивается CRLF.

```sh
build-lsyn/compiler/syntrel start examples/protocol/standards/sdp_profile.lsyn | diff - examples/protocol/standards/sdp_line.lsyn
build-lsyn/compiler/syntrel start examples/protocol/standards/sdp_check.lsyn
```

## Пример RTSP

Генератор проверяет метод `OPTIONS`, одиночные пробелы и версию `RTSP/2.0`. Из результата `parse_line` модуль `rtsp` берёт границы цели запроса и начало полей. Генератор разбирает CSeq по правилу `Rule.Decimal(1, 9)`. Модуль проверяет URI и сужает тип номера до `UInt[32]`.

[Программа проверки](rtsp_check.lsyn) читает два запроса из одного буфера. В первом цель равна `*`, во втором указан URI со схемой `rtsps`. Номер CSeq обязателен и содержит от одной до девяти десятичных цифр. Значение User-Agent необязательно. Пример принимает только однострочные поля ASCII без пробелов перед двоеточием. Оба поля с длиной и кодированием тела запрещены. Лимит сообщения по умолчанию составляет 16 КиБ.

[Готовый парсер](rtsp_fields.lsyn) включён в поставку. После изменения контракта сравните результат генерации с ним из корня репозитория.

```sh
build-lsyn/compiler/syntrel start examples/protocol/standards/rtsp_profile.lsyn | diff - examples/protocol/standards/rtsp_fields.lsyn
```

## MQTT по частям

[Потоковый декодер](mqtt.lsyn) использует тот же `Header`, что и `mqtt.scan`. В `header_buffer` передаётся до пяти байтов заголовка с типом, флагами и полем Remaining Length. Пример можно запустить рядом с `mqtt.lsyn`.

```lsyn
import mqtt

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    var packets = mqtt.Decoder(max_body = 4096)
    assert packets.push_at(b"\xc0") == Ok(None)
    val chunk = b"\x00\xd0\x00"
    val ping = mqtt.Packet(mqtt.Header(12, 0, 0), b"")
    assert packets.push_at(chunk) == Ok(Some((ping, 1)))
    assert packets.push_at(chunk, 1) == mqtt.scan(chunk, 1)
    assert packets.is_empty()
    return Ok(ExitStatus(0))
```

`max_body` ограничивает только тело. Для готового буфера у `mqtt.scan` параметр `max_bytes` учитывает весь пакет. На соединение нужен отдельный декодер. Если пришла ошибка, прекратите разбор этого потока. В конце потока вызовите `packets.finish()`. На границе пакетов результат равен `Ok(())`. Обрыв после первого байта или внутри поля Remaining Length даёт `Truncated.Header`, обрыв тела даёт `Truncated.Body`. Содержимое тела остаётся байтами.

Для источника блоков создайте `var packets = mqtt.Decoder(max_body = 4096).records()`. Вызов `packets.read(inout source)?` даёт `Some(packet)` для каждого полного пакета, включая PINGREQ с пустым телом. [Проверка](mqtt_check.lsyn) показывает обрыв поля длины после двух полных пакетов.

## Пример DNS

```lsyn
import dns

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val request = dns.query(4660, [b"www", b"example", b"org"])
    val packet = dns.encode(request).ok().value_or(b"")
    assert dns.decode(packet) == Ok(request)
    stdout.write_bytes(packet)?
    return Ok(ExitStatus(0))
```

Сохраните пример рядом с [dns.lsyn](dns.lsyn). Он создаёт запрос адреса IPv4 и выводит его байты. Сетевых обращений нет. Имя задаётся списком бинарных меток. Пустой список соответствует корню. Точка внутри метки остаётся обычным байтом. Необязательный третий аргумент `query` выбирает тип записи, например 28 для AAAA.

* `decode` принимает ровно одно сообщение без префикса длины. `encode` проверяет совпадение четырёх счётчиков заголовка с размерами секций. Поддерживается операция QUERY, включая ответы. Для других операций доступен отдельный `read_Header`.
* `encode_tcp` добавляет двухбайтовую длину. `scan_tcp(stream, start)` возвращает `Ok(None)` до получения всего кадра, затем `Ok(Some((message, next)))`. Абсолютная позиция `next` указывает на следующий префикс длины. Повреждение внутри уже полученного кадра даёт ошибку. Для ограничения тела без двух байтов длины используйте `scan_tcp_limited(stream, max_bytes, start)`.
* Для отдельных блоков создайте `var frames = dns.TcpDecoder(max_bytes = 4096)` на соединение. Вызов `frames.push_at(chunk, start)` при `Ok(None)` сохраняет незавершённое сообщение. Передайте следующий блок с нулевой позиции. При `Ok(Some((message, next)))` продолжайте с позиции `next` того же блока. После ошибки прекратите разбор этого потока. При завершении потока `frames.is_empty()` позволяет отличить границу сообщения от обрыва.
* Для чтения целых сообщений создайте `var messages = dns.TcpDecoder(max_bytes = 4096).records()`. Вызов `messages.read(inout source)?` возвращает `Option[dns.Message]`. При ошибке разбора можно получить исходные байты через `messages.take_buffered()`. [Пример](dns_check.lsyn) проверяет восстановление двухбайтового поля длины, пришедшего в разных блоках.
* `Data.Target` хранит одно имя для NS, MD, MF, CNAME, MB, MG, MR и PTR. Для MX, MINFO и SOA предназначены варианты `Mail`, `Pair` и `Authority`. Внутри SOA пять числовых полей описывает структура `SoaTimes`.
* Остальные данные хранятся как `Data.Raw`. Для A и AAAA класса IN проверяется длина. В соответствии с [RFC 3597 §4](https://www.rfc-editor.org/rfc/rfc3597.html#section-4) в неизвестных данных указатели не ищутся. Не используйте побайтовый перенос необработанных записей со старыми нестандартными ссылками на смещения в исходном пакете.
* Для указателей принимаются только границы уже разобранных меток и имён. Ссылки внутрь неразобранных данных отклоняются. Кодировщик выбирает самое длинное совпадающее окончание с учётом регистра. Входное расставление указателей при повторной записи может измениться.

[Проверки DNS](dns_check.lsyn) сравнивают восстановленные структуры. [Независимая упаковка](../../../compiler/tests/cli_dns.py) проверяет точные байты ответа с одной A-записью и ответа со всеми четырьмя секциями. Пример не выполняет запросы к резолверу, проверку подписей или кэширование.

## Как добавлять новые стандарты

1. Укажите документ, раздел и версию формата. Подберите примеры корректных и повреждённых сообщений.
2. Опишите раскладку байтов через [структуры Syntrel](../README.md). Порядок полей, длины и битовые группы должны быть видны в коде.
3. Отдельно проверьте правила, зависящие от значений полей или роли участника. Например, тип `UInt[8]` допускает ноль, а SOCKS5 требует ненулевое число методов в приветствии.
4. Для протоколов с несколькими состояниями опишите допустимые переходы. Для потока проверяйте чтение частями и несколько сообщений в одном буфере.
5. Сравните результат с байтами из стандарта либо с независимой реализацией. Проверьте неполные данные, неверные длины и ограничения ресурсов. Отметьте неподдерживаемые возможности в таблице.

В DNS счётчики секций расположены отдельно от самих списков, а сжатые имена ссылаются на предыдущие байты сообщения. Эти зависимости проверяет код на Syntrel поверх автоматически созданных парсеров. Размер списка уже можно взять из вложенного заголовка. Для автоматического разбора секций DNS ещё нужен общий контекст сообщения для обработчиков сжатых имён.
