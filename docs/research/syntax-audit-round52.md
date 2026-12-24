# Аудит Syntax 1.0 — итерация 52: реальные origins конфликтующих контекстных имён

Дата: 2026-12-06. ADR 102. Сохраняем контекстную, а не глобально зарезервированную природу result, value, Self. Уточняем связанные места диагностики уже запрещённых форм.

## 1. Воспроизведение

До изменения при конфликте явно написанного имени с контекстным связыванием отмечался только один токен заголовка, хотя источник конфликта был синтаксически известен. На обоих парсерах следующие шесть форм давали пустой related: параметр result при нескольких ensures, capture result при ensures, generic value при where, owner generic Self в interface, member generic Self в extend и generic интерфейсной сигнатуры. Это противоречило уже принятому принципу точных связанных координат и модели synthetic origins (ADR 095).

Например (намеренно ошибочный исходник):

~~~text
function run(result: Int):
    ensures true
    ensures true
    pass
~~~

Primary — result в первой строке, но контекст result образуют обе строки ensures. Старое сообщение не показывало ни одной их позиции. Аналогично, Self в generic связанной функции вводится не самой функцией как физический токен, а владеющим associated declaration.

## 2. Контракт

- Primary — написанный конфликтующий binder, который разработчик может переименовать. Related отмечают фактические origins контекста, а не выдуманный физический идентификатор. Координата origin может идти до или после primary.
- Для result первичный связанный якорь — первое ensures (contextual result introduced here), далее каждое ensures той же сигнатуры (same contextual result in another ensures). Все они обозначают одно контекстное значение, даже если условие не использует его имя буквально. Тот же принцип для параметра, generic и явного capture, обычной/вложенной функции, сигнатуры, метода и ABI.
- Для value у distinct type связанная точка — действительное keyword where (contextual value introduced here). Имя value вне этого ограничения не резервируется.
- Self в owner generic и непосредственной member generic-сигнатуре связывается с настоящим keyword interface/impl/extend, которому принадлежит член (contextual Self introduced by this associated declaration). Не указываем функцию как источник фиктивного Self и не указываем предшествующий атрибут или visibility вместо owner-head. Среди отдельных независимых associated declarations конфликт относится только к своему владельцу.
- Никакой новой области или запрета: result без ensures, result в локальном теле или параметре вложенной лямбды, value без where, Self в несвязанном generic или локальной вложенной функции сохраняют допустимость. Типы, права, эффекты и разрешение Self продолжают относиться к HIR. Origin не является целью rename.

## 3. Реализация

В [validate.py](../../research/final_syntax/validate.py) check_clauses собирает настоящие postcondition nodes и передаёт их позиции через related при нарушении уникальности header-binding. Проверка distinct обращается к сохранённому where_clause, а не к косвенному последнему слоту AST. Проверка Self проводится в конкретном owner interface/impl/extend и его непосредственных signature/method_definition: используются существующие meta позиции actual owner. Отдельная проверка receiver self остаётся в member. Сообщения прежней основной причины сохранены. [binding_scope.py](../../research/final_syntax/binding_scope.py) по-прежнему индексирует synthetic result/value только у корректных исходников; не вводится type-binding Self в синтаксической карте и не меняется принятая грамматика.

## 4. Проверка

[diagnostic_audit.py](../../research/final_syntax/diagnostic_audit.py) — 12 форм owner/header result × 1/2/3 ensures, три where-формы и три associated owners × owner/member × type/const generic. Всего **51 конфликтный сценарий, 102 primary, 174 related и 828 точек UTF-8/UTF-16/UTF-32**, обе реализации; независимые исходные markers, CRLF, emoji, inline attributes, связанные функции после иных членов. 18 отдельных проверок контекстов, в которых те же имена допустимы. Целевой прогон 0 ошибок. Одни и те же условия с несколькими ensures проверяются даже без literal result в условии.

[repl_audit.py](../../research/final_syntax/repl_audit.py) добавляет точное пользовательское сообщение с двумя ensures-origin, а в аудит законченной части — три плохих префикса с result/value/Self и прежнюю матрицу из девяти незавершённых хвостов. Это проверка сохранения всех related positions в REPL, не попытка исполнять незавершённое объявление. Добавлены 3 положительных и 5 отрицательных fixtures.

~~~sh
./research/final_syntax/run-check.sh --diagnostics
./research/final_syntax/run-check.sh --all
~~~

Полный регрессионный прогон завершён с кодом 0: 67 блоков документации, 3 CLI-программы, 443 положительных и 540 отрицательных fixtures, 3955 дифференциальных случаев, 2500 генеративных, 3591 layout-вариант, 1938 уникальных REPL-префиксов и 120 явных REPL-сценариев. REPL sealed units: 288 предшествующих ошибок (54 новых), 142 корректные продолжения; две точные проверки отдельного contextual сообщения. 1080 отображённых отрицательных диагностик, 4497 структурированных точек корпуса. Прежние 40 contract origins, 42 header views и 20 context links в scope-map подтверждены. 166/166 видимых AST-видов, 54/54 сохраняемых альтернатив, 0 конфликтов производной LALR-грамматики, прежние 58 ключевых слов. Все 21 специализированный отчёт без ошибок. [Диагностика](../../research/final_syntax/diagnostic-results.json), [Scope](../../research/final_syntax/scope-results.json), [REPL](../../research/final_syntax/repl-results.json).
