# A.O.T. 3 — мод РПГ-7В «АРГУМЕНТ-01» (исходный код)

![РПГ-7В в прицеле ПГО-7В](docs/screenshots/03_scope_blast.jpg)

Мод добавляет в **Attack on Titan 3 / A.O.T. 3** (Steam) гранатомёт РПГ-7В: своя 3D-модель в руках,
прицел ПГО-7В с плечевой камерой, выстрел ракетой с взрывом по титанам, собственные звуки,
стрельба на земле и в полёте на УПМ.

В этом репозитории — **открытый исходный код** runtime-части мода (`dinput8.dll`) и генераторов модели,
текстур и звуков. **Установщика здесь нет.** Готовый мод с установщиком:

- Telegram-бот **[@VhodEstBot](https://t.me/VhodEstBot)** — команда `!Bazuka`

## Управление (по умолчанию)

| Действие | Клавиатура и мышь | Геймпад |
|---|---|---|
| Достать / убрать РПГ | `5` | `LB + RB` |
| Прицел ПГО-7В (держать) | `Mouse4` или `6` | держать `LB` |
| Выстрел | `ЛКМ` в прицеле, `Mouse5` | `B` |
| Мод вкл / выкл | `F9` или пункт в меню `Esc` | — |
| Перечитать настройки | `F10` | — |

Все клавиши и параметры настраиваются в `rpg7_mod.ini` (рядом с `AOT3.exe`).

## Как это устроено

- `src/` — C++20 x64 прокси `dinput8.dll`. Перехваты движка (Katana) находятся по сигнатурам байтов
  в `AOT3.exe` и **отключаются сами**, если сигнатура не совпала (например, после обновления игры) —
  тогда соответствующая функция просто не работает, игра не ломается.
- Ключевые модули: `equip_*` (оружие в руках), `fx_aim.cpp` и `ads_overlay.cpp` (прицел и камера),
  `fx_launch.cpp` (выстрел), `ground_motion.cpp` (анимация прицеливания на земле),
  `sfx_synth.cpp` / `sfx_player.cpp` (процедурные звуки и микшер 48 кГц), `pause_menu.cpp` (пункт в меню `Esc`).
- `assets_3d/` — генерация модели РПГ-7В в Blender и PBR-текстур (процедурно, без сторонних ассетов).
- `sfx/` — генератор звуков выстрела, взрыва и доставания.

Файлы игры и извлечённые из неё данные в репозиторий не входят.

## Сборка DLL

Нужен WinLibs MinGW-W64 (x86_64, UCRT, GCC с C++20) в `PATH` или в переменной `MINGW_GPP`:

```powershell
powershell -ExecutionPolicy Bypass -File src\build.ps1
```

Результат: `build\dinput8.dll` и `build\rpg7_mod.ini`. Одна DLL без установщика работать
не будет полностью: модель, анимации и эффекты ставит установщик из Telegram-бота.

## Совместимость

- Steam-версия A.O.T. 3 (Windows x64). Совместим с русификатором.

---

# A.O.T. 3 — RPG-7V "ARGUMENT-01" mod (source code)

Adds an RPG-7V rocket launcher to **Attack on Titan 3 / A.O.T. 3** (Steam): a custom 3D model in hand,
PGO-7V scope with an over-the-shoulder camera, rocket launch with explosions that hit Titans,
custom sounds, firing on the ground and during ODM flight.

This repository contains the **open source code** of the runtime part (`dinput8.dll`) and of the model,
texture and sound generators. **The installer is not included.** Get the ready-to-play mod with the
installer from the Telegram bot **[@VhodEstBot](https://t.me/VhodEstBot)** (command `!Bazuka`).

Controls: `5` draw/stow, hold `Mouse4` (or `6`) to aim, `LMB` in the scope or `Mouse5` to fire,
`F9` toggles the mod, `F10` reloads `rpg7_mod.ini`. Gamepad: `LB+RB` draw, hold `LB` aim, `B` fire.

All engine hooks are located by byte signatures and disable themselves if the game binary changes.
Build: `powershell -ExecutionPolicy Bypass -File src\build.ps1` (WinLibs MinGW-W64, C++20).
No game files or extracted game data are included.

## License

MIT, see [LICENSE](LICENSE). A.O.T. 3 / Attack on Titan belong to their respective owners;
this is an unofficial fan mod.
