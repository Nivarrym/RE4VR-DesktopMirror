[Русский](#русский) · [English](#english)

---

## Русский

# RE4VR Desktop Mirror

Плагин для REFramework, который даёт игроку в Resident Evil 4 (2023) с VR **неискажённую
картинку 16:9 на мониторе**, не трогая изображение в шлеме.

Стоковое окно игры получает бэкбуфер размером со шлем (портретный), и DXGI растягивает его
в 16:9-окно — поэтому на десктопе картинка сплющена, а интерфейс смещён. Плагин копирует
кадр игры, вырезает из него область 16:9 и показывает её в своём окне без рамки поверх игры.
Ничего в рендере игры не меняется и мод не патчится: плагин загружается сборкой REFramework,
которая входит в мод, из папки `reframework/plugins`.

### Требования

* Resident Evil 4 (2023) с модом RE4VR (любая сборка, чей REFramework грузит плагины из
  `reframework/plugins` и отдаёт колбэк `on_present`).
* Windows 10 или новее, плагин собран под x64.
* Для сборки: Visual Studio 2022 (MSVC, x64) и CMake 3.20+.

### Сборка

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

Результат: `build/Release/RE4VRDesktopMirror.dll`.

### Установка

Скопировать DLL в папку плагинов игры и запустить игру:

```
<игра>/reframework/plugins/RE4VRDesktopMirror.dll
```

При первом запуске плагин создаёт `<игра>/reframework/data/desktop_mirror.ini` со значениями
по умолчанию и пишет лог в `<игра>/reframework/desktop_mirror_plugin.log`.

Удалить DLL — этого достаточно для удаления; больше ничего не затрагивается.

### Настройка

Файл `<игра>/reframework/data/desktop_mirror.ini`:

| Ключ | По умолчанию | Значение |
|---|---|---|
| `enabled` | `true` | При `false` плагин не делает ничего: ни колбэка, ни потока, ни окна. |
| `hide_key` | `F10` | Скрыть и показать окно зеркала. |
| `zoom` | `1.0` | Кадрирование в VR: `1.0` — вся ширина кадра, меньше — крупнее. |
| `pan_x`, `pan_y` | `0.0` | Кадрирование в VR: сдвиг, `-1..1` от размера кадра. |
| `stretch_x`, `stretch_y` | `1.0` | Кадрирование в VR: `>1` растягивает ось и срезает края. |
| `flat_zoom`, `flat_pan_*`, `flat_stretch_*` | `1.0` / `0.0` | То же для припаркованного VR. По умолчанию вырезается ровно контент 16:9. |
| `vr_key` | `F9` | Клавиша приостановки и возврата VR. |
| `vr_suspend_lua` | `vrmod:set_vr_suspended(true)` | Lua, выполняемый для приостановки VR. |
| `vr_resume_lua` | `vrmod:set_vr_suspended(false)` | Lua, выполняемый для возврата VR. |
| `vr_combo_lua` | триггер + A | Lua-выражение, опрашиваемое раз в кадр; переход false→true переключает VR. |
| `probe_input` | `false` | Раз в секунду пишет в лог состояния действий мода — для отладки привязок. |

Кадрирование VR (`zoom`, `pan_*`, `stretch_*`) применяется только в VR; плоское кадрирование —
только когда VR припаркован. Чтобы подобрать значения, сравни зеркало со стоковым окном в
плоском режиме (они должны совпасть), а `stretch_y` подбирай уже в VR.

#### Комбо на контроллере

Комбо — любое Lua-выражение над API действий мода, например:

```ini
; LT + X (A)
vr_combo_lua=vrmod:is_action_active(vrmod:get_action_trigger()) and vrmod:is_action_active(vrmod:get_action_a_button())

; A + B
vr_combo_lua=vrmod:is_action_active(vrmod:get_action_a_button()) and vrmod:is_action_active(vrmod:get_action_b_button())
```

Переход false→true вызывает переключение, с защитой 500 мс от двойного срабатывания.
Обработчик продолжает работать, пока VR припаркован, поэтому одно и то же комбо и
приостанавливает, и возвращает VR.

### Как это работает

* Плагин регистрирует `on_present` в REFramework и получает указатели рендера (`device`,
  `swapchain`, `command_queue`).
* Внутри `on_present` (поток игры, с упорядочиванием по кадру) текущий бэкбуфер копируется
  через `CopyResource` на **очереди игры**; копия забирается нашей очередью после ожидания
  fence. Список команд игры и её состояние не затрагиваются. Ссылка на бэкбуфер
  освобождается сразу после копии, потому что DXGI отказывает `ResizeBuffers`, пока такая
  ссылка существует.
* Отдельный поток владеет окном зеркала, его swap chain и своей очередью, и рисует кроп
  треугольником из трёх вершин с UV-прямоугольником из параметров кадрирования. Создание
  окна, очистка и `Present` никогда не выполняются в потоке игры, а окно никогда не забирает
  фокус (`WS_EX_NOACTIVATE`, `SWP_NOACTIVATE`).
* В VR кадр портретный, поэтому зеркало берёт только один глаз: запись не чередует глаза.
* Мышь забирает окно зеркала и пересылает в окно игры с пересчётом координат через тот же
  прямоугольник кропа.
* «Парковка VR» выполняет `vrmod:set_vr_suspended(true)` через Lua-состояние мода. Сеттера
  размера бэкбуфера в Lua мода нет, поэтому припаркованный буфер остаётся портретным; плоская
  картинка 16:9 лежит в нём по центру — именно её и вырезает плоский кроп.

### Известные ограничения

* Источник зеркала — бэкбуфер игры, а мод RE4VR рендерит его в пониженном разрешении
  (например, 1537×1633), поэтому зеркало мягче нативного окна.
* `HTTRANSPARENT` не пропускает клики между потоками, поэтому окно забирает попадание и
  пересылает его; игры, читающие мышь через raw input, потребуют другого пути пересылки.
* Переключение VR меняет размер swap chain; зеркало пересоздаётся, когда бэкбуфер снова
  становится портретным (примерно треть секунды).
* Мультимониторные конфигурации не поддерживаются, кроме «монитор, на котором окно игры».

### Лицензия

MIT, см. `LICENSE`. Сторонние компоненты: Lua 5.4 (MIT, `third_party/lua`) и заголовок
плагинного API REFramework (MIT, `third_party/reframework/API.h`).

---

## English

# RE4VR Desktop Mirror

A REFramework **plugin** that gives Resident Evil 4 (2023) VR players an undistorted, 16:9
image on the monitor while the headset keeps its own, untouched image.

The stock game window receives the headset-sized (portrait) back buffer and DXGI stretches it
into the 16:9 window, so the desktop shows a squashed picture with the UI out of place. This
plugin copies the game's frame, crops a 16:9 region out of it and presents that in its own
borderless window on top of the game. Nothing in the game's rendering is changed and nothing in
the mod is patched: the plugin is loaded by the mod's REFramework build from
`reframework/plugins`.

### Requirements

* Resident Evil 4 (2023) with the RE4VR mod (any build whose REFramework loads plugins from
  `reframework/plugins` and exposes the `on_present` plugin callback).
* Windows 10 or newer, an x64 build of the plugin.
* To build: Visual Studio 2022 (MSVC, x64) and CMake 3.20+.

### Build

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

The result is `build/Release/RE4VRDesktopMirror.dll`.

### Install

Copy the DLL into the game's plugin folder and start the game:

```
<game>/reframework/plugins/RE4VRDesktopMirror.dll
```

On first start the plugin writes `<game>/reframework/data/desktop_mirror.ini` with defaults.
It also logs to `<game>/reframework/desktop_mirror_plugin.log`.

Remove the DLL to uninstall; nothing else is touched.

### Configuration

`<game>/reframework/data/desktop_mirror.ini`:

| Key | Default | Meaning |
|---|---|---|
| `enabled` | `true` | With `false` the plugin does nothing at all: no callback, no thread, no window. |
| `hide_key` | `F10` | Hides and shows the mirror window. |
| `zoom` | `1.0` | VR framing: `1.0` is the full frame width, smaller magnifies. |
| `pan_x`, `pan_y` | `0.0` | VR framing: shift, `-1..1` of the frame size. |
| `stretch_x`, `stretch_y` | `1.0` | VR framing: `>1` magnifies that axis and crops the edges. |
| `flat_zoom`, `flat_pan_*`, `flat_stretch_*` | `1.0` / `0.0` | The same, used while VR is parked. Defaults crop exactly the 16:9 content. |
| `vr_key` | `F9` | Keyboard hotkey that parks and resumes VR. |
| `vr_suspend_lua` | `vrmod:set_vr_suspended(true)` | Lua run to park VR. |
| `vr_resume_lua` | `vrmod:set_vr_suspended(false)` | Lua run to resume VR. |
| `vr_combo_lua` | trigger + A | Lua expression polled once per frame; a false→true edge toggles VR. |
| `probe_input` | `false` | Logs the mod's action states once a second, for debugging bindings. |

The VR framing (`zoom`, `pan_*`, `stretch_*`) applies only while VR is running; the flat
framing applies while VR is parked. To find values, compare the mirror with the stock window
in flat mode (they should match) and tune `stretch_y` in VR mode.

#### Controller combo

The combo is any Lua expression over the mod's action API, for example:

```ini
; LT + X (A)
vr_combo_lua=vrmod:is_action_active(vrmod:get_action_trigger()) and vrmod:is_action_active(vrmod:get_action_a_button())

; A + B
vr_combo_lua=vrmod:is_action_active(vrmod:get_action_a_button()) and vrmod:is_action_active(vrmod:get_action_b_button())
```

A false→true edge fires the toggle, with a 500 ms guard against double firing. The handler keeps
running while VR is parked, so the same combo suspends and resumes.

### How it works

* The plugin registers `on_present` with REFramework and receives the renderer pointers
  (`device`, `swapchain`, `command_queue`).
* Inside `on_present` (game thread, ordered with the frame) the current back buffer is copied
  with `CopyResource` on the **game's** queue; the copy is consumed on the plugin's own queue
  after a fence wait, so neither the game's command list nor its state is disturbed. The back
  buffer reference is released as soon as the copy completes, because DXGI refuses
  `ResizeBuffers` while one exists.
* A dedicated thread owns the mirror window, its swap chain and its command queue, and draws
  the crop with a three-vertex triangle and a UV rectangle computed from the framing
  parameters. Window creation, clearing and `Present` never run on the game's thread, and the
  window never takes focus (`WS_EX_NOACTIVATE`, `SWP_NOACTIVATE`).
* In VR the frame is portrait, so the mirror samples one eye only: the recorded image never
  alternates between eyes.
* Mouse input is taken by the mirror window and posted to the game window with coordinates
  mapped through the same crop rectangle.
* "Park VR" runs `vrmod:set_vr_suspended(true)` through the mod's own Lua state. The mod has no
  Lua setter for the back buffer size override, so the parked buffer stays portrait; the
  engine's flat 16:9 image sits centred inside it, which is exactly what the flat crop takes.

### Known limitations

* The mirror's source is the game's back buffer, which in the RE4VR mod is rendered at reduced
  resolution (for example 1537x1633), so the mirror is softer than the native window.
* `HTTRANSPARENT` does not pass clicks across threads, so the mirror takes the hit and forwards
  it; games that read the mouse through raw input instead of window messages would need a
  different forwarding path.
* Toggling VR off and on changes the swap chain size; the mirror re-creates itself when the
  back buffer becomes portrait again (about a third of a second).
* No support for multi-monitor setups other than "the monitor the game window is on".

### License

MIT, see `LICENSE`. Third-party components: Lua 5.4 (MIT, `third_party/lua`) and the
REFramework plugin API header (MIT, `third_party/reframework/API.h`).
