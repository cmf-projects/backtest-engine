# ТЗ: популяции стратегий в backtest venue

Техническое задание по итогам дизайн-сессии.  
Смежные документы:

- **ориентация для агентов** — [`CONTEXT.md`](CONTEXT.md)
- **план работ (писать код)** — [`POPULATION_IMPL.md`](POPULATION_IMPL.md)
- черновик архитектуры — [`POPULATION_PLAN.md`](POPULATION_PLAN.md)
- глоссарий — [`GLOSSARY.md`](GLOSSARY.md)

**Статус:** согласованный каркас + явный список открытых пунктов (§8).  
**Не в этом документе:** построчный код, калибровка `λ`, замена JSONL на бинарный формат.

---

## 1. Цель

Venue обслуживает **популяции** стратегий на **общей ленте** (один `pop_ts`),
при этом у каждой стратегии **свой** effective book на **каждую** ногу bundle
(свои resting + свой impact). Логику геномов / популяций ведёт **Trading Engine**;
связь с venue — **unix domain socket** (создание очередей) + **две SPSC** на
прогон (весь протокол), **pull** по одному тику.

**Книги популяции (канон):** до **трёх** компонент — **spot**, **futures**,
**option**. Если какой-то ноги нет в датасете / Open — считаем **меньше**
(1 или 2); не подставляем пустышку «ради тройки». Один `pop_ts`, merge лент
по `ts_ns` (§6).

**Сейчас в коде** (`Population`) — ещё **одна** книга; это отставание
реализации, не смена договорённости.

**gRPC снят с канона:** отдельный runtime и лишняя стоимость на горячем пути.

CMF TCP path из репо снят; мультиплекс популяций — только UDS + SPSC.

---

## 2. Роли и границы

| Роль | Процесс | Ответственность |
| --- | --- | --- |
| **Venue** | `population_venue` | Датасет, TapeWindow, матч, impact, working orders, Tick/Trades; слушает UDS |
| **Trading Engine** | внешний процесс | Подключается к UDS, открывает популяцию, код стратегий, учёт филлов / маржи / PnL |
| **Strategy (геном)** | внутри Trading Engine | Решение по view; помнит в основном **сделки**; working book не дублирует |

Стратегии **не конкурируют** за книгу и **не видят** чужие ордера/филлы.

---

## 3. Модель времени и видимости (канон D)

Один clock на популяцию: **`pop_ts`**.

На шаге `t`:

```text
view_ts_i      = t - md_lag_i     # что видит слот i
t_seen         = t                # момент решения
effective_ts_i = t_seen + Δ_i     # когда новый ордер matchable
```

| Параметр | Где | Смысл |
| --- | --- | --- |
| **`md_lag`** | per-slot | Устаревание MD (сеть + пересчёт). View = effective book на `t - md_lag` |
| **`Δ`** | per-slot | Задержка ордерного канала до матчера |
| **Модель B** | частный случай D | `md_lag = 0`, `Δ` как задано (ближе к CMF/live view) |

Нет look-ahead: стратегия не видит ts > `t - md_lag`. Пока `t < md_lag` или
`t - md_lag` раньше первого снапшота, слот не получает книгу.

**Снято с канона (относительно старого черновика плана):** разный `virtual_ts` у
слотов, `HorizonOffset`, leader `argmax(offset)`, catch-up догон внутри
популяции. Разница во времени между стратегиями = только `md_lag` и `Δ`.

---

## 4. Лента и память (одна на популяцию, книг — до трёх)

Один `pop_ts` и одно окно времени на популяцию; внутри — **до трёх** file-книг
(spot / futures / option), у каждой свой `TapeWindow` / cursor по своему JSONL.
Слот держит **ImpactState + Working на каждую присутствующую** ногу.

```text
SnapshotFloor = pop_ts - max_i(md_lag_i)   # хватает истории для самого «тупого» view
TapeWindow_c  = snap@floor ⊕ BookDelta… ⊕ … до pop_ts   # per component_id
```

- Bundle (1…3 ноги) мержится в общий timeline по `ts_ns`; читается **один раз**
  в окна компонент.
- **BookDelta** = патч шага ленты **одной** ноги (100→101). Не называть «offset».
- Нога без события на этом `t` → **keep last** её file-book.
- При **Advance**: `pop_ts` += шаг; полы окон ползут; префиксы можно дропнуть.
- Слот **не** копирует file-book; только `ImpactState` + Working **per component**.

Effective book слота × ноги:

```text
effective_qty[c] = max(0, file_qty[c] - eaten_slot[c])
+ resting orders этого слота по component_id c
```

**Impact:** per-slot × component `eaten` + экспоненциальное восстановление при
живом уровне в файле этой ноги; уровень исчез → сброс eaten. **`λ` — per-slot
и обязан быть больше нуля.** Open с `λ = 0` — ошибка: иначе один и тот же объём
файла исполняется на каждом шаге.

---

## 5. Транспорт: Unix socket + SPSC

**Инвариант:** логика протокола (§5.3–5.4, state machine, типы сообщений)
**та же**, что была задумана для stream. Меняется только носитель:
всё общение прогона — **через пару очередей**; отдельно — канал, который
эти очереди **создаёт**.

### 5.1 Топология

| Решение | Выбор |
| --- | --- |
| Управляющий канал | **Один** долгоживущий UDS (full duplex): Engine ↔ Venue |
| Общение прогона | **Две SPSC на популяцию** — протокол тиков только здесь |
| Мультиплекс | Create / SessionEnded / служебное на **том же** UDS с `population_id` |
| Кто ведёт часы | **Pull:** Engine; venue сам тики не пушит |
| Шаг | **Последовательно каждый тик** (или будущий coarse stride) |
| CMF TCP | Только 1-slot smoke |
| gRPC | **Не используем** |

```text
Trading Engine ════ 1× UDS (всегда) ════ Venue     # create / reject / SessionEnded / …
        │                                    │
        ├── pop1: 2×SPSC  (тики)             │
        ├── pop2: 2×SPSC                     │
        └── …
```

**Не** accept-per-population и не второй сокет «для ответа»: один stream уже
full duplex. Независимые популяции = разные пары SPSC + сообщения на общем UDS.

**Квоты (позже):** нет квоты → reject Create на UDS, SPSC этой pop не поднимаем.
UDS при этом **не** рвём.

Зачем pull: engine может не успевать считать популяцию; без Advance рынок не
убегает, старые снепшоты не дропаются раньше времени.

Зачем один тик за round-trip: видна динамика исполнения; можно докинуть ордера
на следующем тике. Немой `Advance(+N)` без промежуточных view/trades — **не
делаем**.

### 5.2 Канал создания vs очереди

1. Engine **один раз** dial’ит главный UDS (или переподключается, если venue
   перезапустили). Сокет живёт, пока жива связь Engine↔Venue.
2. На UDS: **`Create`** (`population_id` + …) → venue поднимает **2×SPSC** для
   этой pop \| reject (квота / ошибка). Ответ с handles на том же UDS.
3. Протокол тиков этой pop — **только её** очередями:
   - **out** (venue → engine): OpenAck, Tick, OrdersAck, End, Error;
   - **in** (engine → venue): Open, OrderBatch, Advance, Close.
4. Конец pop: SPSC терминал → UDS **`SessionEnded`** с тем же `population_id`
   → ждать Close по SPSC \| timeout → **снести только эту пару SPSC**.
   Главный UDS **остаётся** для других / следующих популяций.
5. Несколько pop параллельно: несколько Create на одном UDS; служебные
   сообщения различаем по `population_id`.

UDS **не** несёт Tick/Orders. In-process API **пока не делаем**.

### 5.3 Типы событий (логическая схема; имена как в proto-черновике)

Фрейминг байтов в SPSC — отдельный шаг; **gRPC не цель**.
Логические типы и state machine **без изменений по смыслу**.

| Когда | Направление | Тип | Канал | Содержимое |
| --- | --- | --- | --- | --- |
| Подготовка | Engine ↔ Venue | create queues | UDS | handles 2×SPSC или отказ (квота) |
| Финал | Venue → Engine | **`SessionEnded`** | UDS | итог прогона: ok / fatal (+ code); см. §5.5 |
| Старт | Engine → Venue | `Open` | SPSC in | конфиг популяции |
| Старт | Venue → Engine | **`OpenAck`** | SPSC out | всегда; `status` + при ERROR — `errors[]` |
| Каждый тик | Venue → Engine | `Tick` | SPSC out | books + trades; затем ждём клиента |
| После Tick | Engine → Venue | `OrderBatch` **или** `Advance` | SPSC in | другого не ждём |
| Если OrderBatch | Venue → Engine | **`OrdersAck`** | SPSC out | всегда; `status` + при ERROR — `errors[]` |
| После ok Ack | Engine → Venue | `Advance` | SPSC in | затем venue → следующий Tick \| End |
| Конец ленты | Venue → Engine | `End` | SPSC out | **без ack** — закрыть прогон |
| Graceful stop | Engine → Venue | `Close` | SPSC in | **без ack** в любом клиентском стейте |
| Сбой протокола | Venue → Engine | `Error` | SPSC out | неверный стейт (см. ниже) |

**Почему Ack, а не bare Error:** после `Open` / `OrderBatch` клиент всегда ждёт
один тип (`OpenAck` / `OrdersAck`). Сначала смотрит **`status`**:
`ACK_STATUS_OK` → всё хорошо, `errors` пуст; `ACK_STATUS_ERROR` → смотреть
`errors[]`.

- **`OrdersAck` ERROR:** wire/схема — на потом (**recoverable ack**): all-or-nothing,
  retry batch без сноса. Сейчас битый batch → fatal §5.5.
- **`OpenAck` ERROR:** сломанный конфиг → fatal §5.5 (ждать Close | timeout).
  Отказ по **квоте** — ещё на UDS, до выдачи SPSC.

Филлы — в `Tick.trades`.

`End` / `Close` / фатальный `Error` на SPSC — сигнал **стратегическому** циклу;
официальное закрытие сессии для Engine — всегда **`SessionEnded` на UDS** (§5.5).

### 5.5 Завершение и ошибки (UDS + SPSC)

| Класс | Когда | Куда | Поведение |
| --- | --- | --- | --- |
| **Create reject** | квота / нельзя поднять SPSC / битый create | **только UDS** | очередей нет |
| **Fatal run** | `OpenAck` ERROR, protocol `Error`, авария venue | SPSC `Error` (best-effort) + UDS `SessionEnded{fatal}` | стратегия **не** чинит; ждём `Close` или timeout |
| **SM stall** | оба пишут / никто не читает; прогресса по фазе нет | UDS `SessionEnded{fatal, DRAIN_TIMEOUT}` (+ SPSC Error best-effort) | см. ниже |
| **Normal end** | лента кончилась | SPSC `End` + UDS `SessionEnded{ok}` | штатный выход |
| **Client Close** | Engine сам закрыл | UDS `SessionEnded{ok, CLIENT_CLOSE}` | без критики |
| **Recoverable ack** | плохой `OrderBatch`, retry без сноса | `OrdersAck` ERROR | **позже** (§8.2); сейчас не опираемся |

**State machine и «лок» на тике.** В норме фазы чередуются (venue пишет Tick →
engine читает → пишет Orders/Advance → …). Если SM нарушена и стороны
**встали в лок** (оба пытаются писать / никто не читает, очередь не двигается,
фаза не меняется) — это fatal, не busy-wait forever:

1. Ждём **`drain_timeout`** (default **60s**, venue config) **без прогресса**
   (нет успешного read/write по ожидаемой фазе, нет Advance/Close).
2. По таймауту: venue аварийно завершает **эту** pop — кратко в
   `SessionEnded{fatal, DRAIN_TIMEOUT, message}` по **UDS** (крит. диагноз
   обязателен), SPSC Error best-effort если ещё можно.
3. Снос только пары SPSC этой pop; главный UDS жив.

При соблюдении SM mid-send большого Tick в пустое кольцо не должен упираться
в «полную очередь из‑за отставания»; stall — симптом сломанной фазы / зависания.

**Fatal: ожидаем `Close` от Engine.** Стратегия читает Error / SessionEnded →
шлёт `Close`. Venue после `Close` → teardown.

**Обязательный drain, пока ждём Close.** Если venue **перестанет читать** in,
Engine упрётся в полный SPSC и **не сможет** записать `Close` → ложный дедлок
и только timeout. Поэтому после решения fatal:

- venue **продолжает `TryPop` / `TryRecv` с in** до Close или timeout;
- всё, кроме `Close`, **выбрасывает** (не обрабатывает как живой протокол);
- `Close` → нормальный teardown этой pop.

Зеркально Engine при своём fatal: пока пишет Close / гасит pop — **дочитывает
out** (Error, хвосты Tick), иначе venue не сможет дописать Session-path в out.

**Если `Close` не пришёл за `drain_timeout`:** аварийный снос SPSC этой pop;
диагноз уже в `SessionEnded` на UDS.

**Почему ещё и UDS.** SPSC может быть полной / engine не в цикле — Error в
очереди best-effort. `SessionEnded` на сокете — гарантированный итог.

**Порядок fatal teardown (venue):**

```text
1. SPSC out ← Error | OpenAck ERROR   (best-effort)
2. UDS ← SessionEnded{fatal, reason_code, message}
3. Пока !Close && !timeout:
     drain in (pop/recv); Close → break; иное → discard
4. Снести **только** SPSC этой pop; UDS жив
```

**Normal end:** SPSC `End` → `SessionEnded{ok, population_id}` → тот же
**drain in до Close** \| timeout → снос SPSC этой pop.

Если out полна на шаге 1 — не крутиться вечно (reserved slot / drop-oldest);
истина для диагноза — в `SessionEnded`.

**Create reject** — ответ на UDS, без SPSC; UDS жив.

**Не делаем сейчас:** mid-run repair стратегии; recoverable `OrdersAck` как
основной путь (заложим wire позже); busy-spin без `drain_timeout` при SM stall.

#### State machine (venue, обязателен)

Venue хранит фазу прогона; неожиданное клиентское сообщение → **`Error`**
и обычно конец прогона.

```text
# UDS уже выдал 2×SPSC (иначе сюда не попадаем)
AwaitOpen
  Open → OpenAck; if status=OK → send Tick → AwaitOrderOrAdvance
         if status=ERROR → §5.5 fatal teardown (OpenAck уже в SPSC)

AwaitOrderOrAdvance          # только что ушёл Tick (или первый после Open)
  OrderBatch → (пока: валидация; битый batch → fatal §5.5;
                позже: OrdersAck ERROR + retry без сноса)
       ok → AwaitAdvance
  Advance  → apply; send Tick | End
       Tick → AwaitOrderOrAdvance
       End  → §5.5 normal (SessionEnded ok → ждать Close | timeout)
  Close    → §5.5 SessionEnded{ok, CLIENT_CLOSE}
  иное (повторный Open, …) → Error → §5.5 fatal (ждать Close | timeout)

AwaitAdvance
  Advance  → apply; send Tick | End → (Tick → AwaitOrderOrAdvance | §5.5 normal)
  Close    → §5.5 SessionEnded{ok, CLIENT_CLOSE}
  OrderBatch / Open / … → Error → §5.5 fatal (ждать Close | timeout)

Запрещено (примеры → Error #3):
  Advance до первого Tick
  Advance, пока ждём ответ на… (нет: Advance из AwaitOrderOrAdvance разрешён —
    это «нет ордеров, двигай время»)
  OrderBatch до Tick / во второй раз подряд без Advance после ok Ack
```

**Итого после Tick:** клиент шлёт либо `OrderBatch` (потом Ack и Advance),
либо сразу `Advance` (пустой интерес к ордерам). `Advance` «в пустоту» до
Tick — ошибка.

Стратегия для маржи/оборота/PnL — по полю **trades**.
Working и ImpactState в venue. На wire:

- **`Open.components`**: **1…3** ноги типичного набора (SPOT / FUTURE / OPTION);
  у каждой уникальный **`component_id`**, `role`, JSONL + class/sec/tick.
  Нет ноги в Open → её нет в Tick (не шлём пустой book «для галочки»).
  Несколько разных future/option (expiries) — допустимо как расширение; канон
  прогона = спот + фьюч + опцион или подмножество.
- **`Tick`**: books / overlays / trades **по `component_id`** для всех ног,
  которые уже дали первое событие.
- **`Tick.books`** содержит общий начальный стакан при одинаковом view.
  Индивидуальные патчи идут в **`SlotTick.books`** по правилам §8.3.
- Order/Trade с `component_id`. Один `Δ` на слот (не три HELLO).

**Реализация:** `Population` принимает 1…3 components; Tick books только для already-present ног (IMPL 3.2–3.3).

### 5.4 Цикл одного тика (логический) — канон

`Δ = 0` **запрещён** (ошибка конфига / Open / слота). `delta_ns` задаёт
точную задержку прихода новой заявки и отмены: `effective_ts = submit_ts + Δ`.
Приход не округляется до следующей строки датасета или шага сетки.

При `step_ns = -1` следующий `Advance` выбирает минимум из времени следующего
события общей ленты, прихода ещё не обработанной заявки и прихода отмены по
всем слотам. Последний известный стакан действует до следующего наблюдения.
Поэтому неизменившаяся строка или событие другого инструмента не нужны для
исполнения заявки в её `effective_ts`.

При `step_ns > 0` сохраняется сетка наблюдений рынка, привязанная к старту
популяции. Приходы заявок и отмен добавляют промежуточные тики, **не сдвигая
сетку**. Перед каждым тиком применяются все снимки с `ts <= t`; заявка
матчится по последнему из них. Стоящие заявки по-прежнему оцениваются при
наблюдении нового снимка своего инструмента: фиксированная сетка может
пропустить промежуточные изменения рынка. Это режим дискретного наблюдения,
а не полный replay всех рыночных событий.

На одном `t` venue проходит все слоты одинаково:

```text
1. apply file snapshots с ts ≤ t                 # если они есть
2. recovery impact по каждому слоту
3. match прибывших заявок; resting — только если наблюдался снимок компоненты
4. применить отмены, пришедшие в t, к оставшемуся объёму
5. Venue → Engine Tick (SPSC out): books + trades
6. Engine → Venue: OrderBatch → OrdersAck → Advance либо сразу Advance
7. Advance: выбрать следующий момент рынка/сетки или прихода; Tick либо End
```

**Одинаковые времена:** все рыночные снимки на `t` применяются перед матчингом.
Заявка, приходящая на `t`, видит уже этот стакан. Если рынок пересёк стоящую
заявку в момент прихода отмены, сначала допускается исполнение, затем снимается
остаток. Порядок заявок внутри слота — порядок принятия; слоты независимы.

**Промежуточный тик** сам по себе не является новым снимком рынка. Для него
не добавляется запись в историю стакана. По умолчанию патч отправляется
при изменении эффективного view. В режиме `source_snapshot_keyframes`
также передаётся вновь видимый снимок с теми же ценами и объёмами (§8.3).
Стоящий остаток не исполняется повторно только из-за прихода другой заявки,
отмены, шага пустой сетки или события другого инструмента. Исполнения и отмены
выдаются в `Tick.trades` с `pop_ts`, равным моменту обработки.

**Длинный разрыв:** при дыре до следующей котировки больше часа (`kSessionGapNs`)
пустые шаги сетки пропускаются. Приходы внутри разрыва не пропускаются: они
обрабатываются по последнему известному стакану. Такой разрыв сам по себе не
запрещает торговлю; явный календарь торговых сессий здесь не моделируется.
После длинного прыжка сетка начинается заново с момента следующего тика.

**Конец ленты:** сначала обрабатываются оставшиеся приходы заявок и отмен по
последнему известному стакану, затем выдаётся `End`. Просто стоящие заявки
не создают новые моменты времени и не удерживают прогон открытым. Новые
заявки, принятые на завершающих тиках, также проходят свою задержку; клиент
может прекратить такой цикл через `Close`. Прогон не генерирует рыночные
снимки и не придумывает исполнения стоящих остатков после EOF.

**Изоляция:** слоты не видят чужие филлы/ордера и не конкурируют за
ликвидность; матч A не меняет effective B. Правила планировщика одинаковы
для Tape/MergedTape и потоковых Feather-журналов (`sec_code = "*"`).

---

## 6. ComponentBundle (spot / futures / option)

**Договорённость:** популяция считает **до трёх** книг — спот, фьючерс, опцион.
Меньше — нормально, если какой-то ноги нет. Больше трёх ролей в одном прогоне
не цель P0–P1 (несколько expiry одной роли — отдельное расширение).

На один `pop_ts` — merge JSONL ног по `ts_ns`. Нет данных роли → роли нет в
Open / нет в Tick. В `Tick` — effective books **всех присутствующих** ног слота
на его `view_ts` (кодирование — §8.3, §8.5).

Один lookahead/`Δ` на слот, не три разных HELLO на инструмент.

---

## 7. Фазы реализации

| Фаза | Содержание | Готово, когда |
| --- | --- | --- |
| **P0** | Одна популяция; K слотов; impact `λ > 0`; UDS + 2×SPSC; **пока 1 JSONL** ок как подмножество bundle | Детерминированный повтор; pull не обгоняет Engine |
| **P1** | Impact + per-slot `λ`; Match по effective; Working per-slot; trades в Tick; CMF 1-slot зелёный | Филл только у своего слота; recovery; `make run` CMF OK |
| **P1b** | **Обязательный** ComponentBundle: spot + futures + option (или меньше, если нет ноги); merge по `ts_ns` | Один `pop_ts`; в Tick books всех присутствующих ног |
| **Index** | Sidecar `ts → file_offset` / keyframes (старт всё равно с начала файла) | Быстрее читать длинный JSONL |
| **P2** | Multi-population + **квоты**; catalog датасетов; perf (stride и т.д.) | 2+ популяции стабильно; отказ Open при нет квоты |

### Модули кода (ориентир)

| Модуль | Ответственность |
| --- | --- |
| `dataset/` | Bundle, readers, merge, index seek |
| `book/` | Shared file book, deltas, tick math |
| `impact/` | eaten + recovery |
| `match/` | MatchOne vs effective view |
| `population/` | slots, pop_ts, TapeWindow, Advance |
| `transport/uds/` | Unix socket listen; Open / OpenAck; (позже) квоты |
| `transport/spsc/` | Пара очередей на прогон: venue→engine data, engine→venue requests |
| `transport/cmf/` | 1-slot adapter |

---

## 8. Осталось рассмотреть

Ниже — открытый frontier. Пока нет ответа, в реализации брать явный TODO / не
зашивать молча.

### 8.1 Порядок внутри тика — **закрыто**

Канон = §5.4 (вариант 1): file → recovery → match due → Tick → Order → Advance(PS).

- `Δ = 0` — reject, не «матч в том же тике».
- `trades` в Tick = только филлы due-матча **до** выдачи view (п.3).
- Live CMF-порядок (due по старому book → overwrite → rematch) **не** канон
  популяции.

### 8.2 Control API детали

**Закрыто:** open = `population_id` + параметры → фиксация; mid-run
конфиг/слоты не меняем (§5.2). Транспорт = **UDS control + 2×SPSC data**;
gRPC не делаем.

**Идентификатор ордера:** отдельного venue-`order_id` **нет**. Ключ =
`(slot_id, client_order_id)`. Клиент задаёт `client_order_id` на `Order`; все
ack / partial / fill / cancel / reject — по нему. `Cancel` несёт **тот же**
`client_order_id`, что был на `Order`. После терминального состояния id мёртв;
новый ордер — только с новым id. Уникальность в пределах слота — обязанность
Engine; venue reject’ит дубликат живого id.

**Нумерация (контракт Engine):** в рамках **одной population** `client_order_id`
— плотная возрастающая последовательность `uint64`: старт с **1**, каждый новый
ордер = предыдущий max + 1 (без дыр, без отката назад). Один и тот же числовой
id может жить на разных `slot_id` (ключ всё ещё пара). Это правило — чтобы
venue/engine могли опираться на dense-индекс по oid, а не только на hash-set.

**Закрыто по lifecycle (§5.5):** **один** главный UDS; fatal → Error + SessionEnded
→ **drain in до Close** (не стопать read — иначе дедлок на полной очереди) иначе
timeout; конец pop сносит только её SPSC.

**Ещё открыто / позже:**
- **recoverable `OrdersAck`** — retry batch без сноса прогона (wire можно
  оставить в proto, поведение — не сейчас);
- байтовый фрейминг create/`SessionEnded` / SPSC;
- handles SPSC (path / fd / shm name);
- reserved slot vs drop-oldest при полной out;
- **квоты** — позже.

### 8.3 Кодирование book на wire — **закрыто**

- Bundle в Open: до 3 `Component` (spot / futures / option или меньше);
  уникальный `component_id`; `role` = класс.
- Первый видимый стакан компонента передаётся как **Keyframe** с полной
  заменой обеих сторон. Общий начальный Keyframe в `Tick.books` применяется
  к каждому слоту один раз. В `SlotTick.books` он не дублируется.
- Дальнейшие патчи передаются в `SlotTick.books` отдельно для каждой пары
  слот × компонент. В **Diff** передаётся абсолютный qty, `0` снимает уровень.
- `trades` / Order — с `component_id`.
- Лимит уровней: **64** на сторону (как CMF), пока не решим иначе.

#### Подсчёт наблюдений рынка

Параметр `source_snapshot_keyframes` из `options/population_venue.toml`
действует на все сессии процесса venue. По умолчанию он равен `false`.
В этом случае одинаковые эффективные стаканы не порождают патчей, а
изменения передаются как Diff или как полный Keyframe при длинном Diff.
Считать исходные наблюдения по числу таких патчей нельзя.

При `source_snapshot_keyframes = true` venue на каждом тике выбирает
последний снимок компонента с `ts_ns <= pop_ts_ns - md_lag_ns` для каждого
слота. Первое появление снимка и каждая смена его `ts_ns` дают **Keyframe**
даже при неизменном BBO. Он содержит полный эффективный стакан слота с учётом
текущего impact. Если снимок остался тем же, изменение только из-за сделки
или восстановления ликвидности даёт **Diff**. Если нет и такого изменения,
патча нет. Совпадение нового снимка и исполнения даёт один Keyframe и запись
в `trades`.

Для счётчика по инструменту клиент применяет патчи и учитывает Keyframe
нужного `component_id` из `Tick.books[0:n_books]` и своего
`SlotTick.books[0:n_books]` **до** отбрасывания совпадающих стаканов.
Каждый компонент считается отдельно. Diff, исполнение или сам факт получения
Tick счётчик не увеличивают. При 12 одинаковых двусторонних снимках с разными
временами, `step_ns = -1` и нулевом лаге вход после 10 обновлений приходится
на 11-й снимок, включая начальный.

Режим не добавляет тиков и не меняет формат wire. В нём нет отдельного
номера строки и времени источника. При фиксированном шаге или лаге несколько
строк между наблюдениями видны как один снимок. При EOF нет дополнительных
тиков только для раскрытия отложенных данных. Для одного компонента в одном
тике передаётся максимум один патч. По BBO нельзя восстановить глубину.
Количество вызовов `on_update` зависит также от фильтров клиента. Клиенты,
которые обновляют время свежести котировок по Keyframe (включая
`trading-engine`), могут обновить его и при повторном BBO. Полные стаканы
увеличивают объём передачи данных.

Лимит одного закодированного `Tick` для всей популяции составляет 8 МиБ
(`kMaxLogicalBusBytes`). После общей начальной книги полные Keyframe
передаются по слотам. При 32 слотах, 96 одновременно обновившихся компонентах
и 64 уровнях на каждой стороне даже повтор одинаковых снимков превышает
лимит. Venue завершает такую сессию с `ErrorCode::Internal` и сообщает
фактический размер и лимит в байтах. Уменьшите число слотов или компонентов
на популяцию. Увеличение `drain_timeout_ms` не влияет на лимит.

### 8.4 Impact на `view_ts` — **закрыто (P0)**

View = file snap на `t - md_lag`, затем **текущий** eaten слота (`ImpactState`
на `pop_ts`), вычтенный из этого старого snap. **Не** реконструируем
исторический eaten «как будто recovery крутился в прошлом».

ADR: упрощение ok для P0 (IMPL 4.2); честнее по md_lag было бы хранить
eaten-timeline — отложено.

### 8.5 Bundle / выравнивание — **закрыто**

- **Не** требуем оффлайн одну ценовую/временную сетку на все JSONL
  (дорого). Venue мержит по `ts_ns` на общем `pop_ts`.
- Компонент без события на этом `t`: **keep last** book этой роли.
- Разный старт файлов: роли без данных ещё не появляются в `Tick.books`
  / пустой view этой роли, пока не придёт первое событие (не ждём
  искусственного align всех трёх).
- На wire: один `Tick`, внутри `books[]` / overlays **по `component_id`**.

### 8.6 Индекс и старт

**Старт прогона:** всегда с **первого** события датасета (mid-file seek нет;
`ts_start` в Open убран).

Индекс (если понадобится позже) — для ускорения чтения/keyframes, не для
старта с середины дня в текущем каноне.

### 8.7 Семантика TIF / очередь — **закрыто**

- **TIF:** DAY (rest leftover), IOC (match → cancel leftover), FOK (all-or-nothing
  иначе reject) — как в текущем CMF venue.
- **Очередь:** внутри слота — порядок отправки стратегией; между слотами
  конкуренции нет (§5.4).

### 8.8 Multi-population fairness

- Несколько прогонов (пар SPSC) в одном процессе venue: thread-per-population? пул?
- CPU quantum между популяциями.
- Квоты на число одновременных Open (см. §5.1) — отдельный рычаг.

### 8.9 Ускорение (не P0)

- Поле `tape_stride` убрано из Open. Склейки нескольких событий файла в один
  Advance нет. Шаг часов — `step_ns`.
- Бинарный датасет вместо JSONL на горячем пути.

### 8.10 Транспортный каркас — **закрыто (семантика)**

UDS Open → OpenAck (+ 2×SPSC при OK); цикл Tick → Orders → Advance по SPSC;
нормальный конец = venue `End`; опционально клиент `Close` = graceful
shutdown only. In-process API не в P0. **gRPC не входит в план.**

Схема сообщений — in-memory / binary framing в `src/transport/` поверх UDS/SPSC
(§8.2); protobuf/gRPC не используем.

### 8.11 Документы

- Синхронизировать [`POPULATION_PLAN.md`](POPULATION_PLAN.md) /
  [`GLOSSARY.md`](GLOSSARY.md) с этим ТЗ (транспорт UDS+SPSC).
- ADR на «один `pop_ts` + UDS/SPSC pull + model D» — по запросу.

### 8.12 Дифф длиннее стакана — **открыто**

Сторона диффа — один вектор: изменившиеся уровни и удаления (`qty = 0`). Сам стакан стороны не длиннее **64**, но дифф этой стороны может дойти до **128** (все 64 новых цены плюс все 64 снятых).

Если в диффе **любой** стороны больше 64 строк, слать keyframe этого компонента, а не diff. Keyframe стороны ≤ 64, поэтому патч и буфер на проводе не нужно держать под 128. `kind` один на обе стороны: длинный diff бидов заменяет и asks тем же полным стаканом.

Done when: в `MakeTick`, если `diff.bids.size() > 64` или `diff.asks.size() > 64`, в тик уходит `BookPatchKind::Keyframe` с полным view. После этого запас `kMaxDiffLevelsPerSide` (128) можно вернуть к 64.

---

## 9. Зафиксированные default’ы (шпаргалка)

| Вопрос | Default |
| --- | --- |
| Конкуренция слотов за книгу | Нет; свой effective + impact |
| Часы популяции | Один `pop_ts` |
| Видимость | Model D (`md_lag` + `Δ`); B = `md_lag=0` |
| Лента | SnapshotFloor + BookDelta window |
| Кто двигает время | Trading Engine (pull Advance) |
| Шаг | Каждый тик, со стримом динамики |
| Транспорт | UDS create + SessionEnded; тики по 2×SPSC; SM stall / нет Close → drain_timeout 60s → SessionEnded{fatal} по UDS; recoverable OrdersAck — позже |
| Старт ленты | Всегда первое событие файла; mid-file seek нет |
| View на wire | books/overlays keyed by `component_id` + trades |
| Bundle | До 3 ног: spot + futures + option (или меньше); `component_id` уникален; нет ноги → нет в Tick; код сейчас ещё 1 книга |
| Выравнивание лент | Merge по `ts_ns` + keep last; без оффлайн-решётки |
| Open / mid-run | `population_id`+params → fix; конфиг mid-run не трогаем |
| Лимит L2 | 64 уровня на сторону |
| Id ордера | `(slot_id, client_order_id)`; venue-`order_id` нет; Cancel = тот же id; **per-pop dense + strictly increasing from 1** |
| Resting priority в слоте | Порядок отправки стратегией (раньше → раньше в матче) |
| Между стратегиями | Нет конкуренции, нет видимости чужих филлов; Tick — батч по слотам |
| TIF | DAY / IOC / FOK; `UNSPECIFIED` → `Error` |
| Side | BUY / SELL; `UNSPECIFIED` → `Error` |
| Phase 1 host | Trading Engine dial’ит venue по UDS (не embed-only) |
| CMF | 1-slot smoke |
| Impact config | Per-slot `λ > 0`; `λ = 0` — ошибка Open |
| Немой multi-tick Advance | Нет |
| `Δ = 0` | Запрещён (ошибка) |
| Порядок тика | §5.4: file → recovery → match due → Tick → Order → Advance(PS) |
| `trades` в Tick | Филлы due-матча на этом `t`, до view |

---

## 10. Вне скоупа

- Смена CMF line-protocol для single-engine пути.
- Калибровка прод-`λ`.
- Полная замена JSONL на колонный формат (только medium-term заметка).
- Global B-tree catalog по всем датасетам (после sidecar на один файл).
