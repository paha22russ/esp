# ESP32 Boiler Control

Текущая версия **4.2.61**. [Восстановление Wi-Fi и резервный профиль](releases/4.2.61/CHANGES_RU.md). Файл `СОСТОЯНИЕ.md` содержит исторические наблюдения.

Проект управления котлом на ESP32 с веб-интерфейсом, MQTT, OTA-обновлением через GitHub и доступом через VPS-туннель.

## Что важно помнить

- Удаленный доступ "из любой сети" работает через VPS, но туннель поднимает **ПК в той же локальной сети, что и ESP**.
- ESP хранит настройки туннеля и отдает готовый конфиг клиента по API.
- Без запущенного `frpc` на локальном ПК доступ через VPS работать не будет.

## Версия и OTA

- Версия хранится в `src/main.cpp` и `version.txt`. Сборка для обновления находится в `firmware.bin`, предыдущая версия в `firmware_prev.bin`.
- Прошивка получает `version.txt` и `firmware.bin` из ветки `main` на GitHub. Обновление доступно только при строго большей числовой версии.
- Для обновления контроллера с сохранением настроек и журнала записывайте только приложение. Веб-интерфейс встроен в прошивку. Загрузка полного образа SPIFFS заменит пользовательские данные.

## Сборка (PlatformIO)

```bash
pio run -e esp32dev
python tests/run_tests.py
node tests/ui_targets_test.js
node tests/faults_test.js
node tests/encoder_ui_test.js
```

Для тестов требуются Python, компилятор C++14 (по умолчанию `g++`, можно указать `CXX`) и Node.js. Release-образ приложения находится в `.pio/build/esp32dev/firmware.bin`.

## MQTT: вкл/выкл системы

Команда:

- `{prefix}/system/set` ← `1` / `0` / `on` / `off`
- `{prefix}/simple/enabled/set` ← то же (альтернатива)

Статус (retain):

- `{prefix}/simple/enabled`
- `{prefix}/system`

Публикация статуса после команды MQTT делается **отложенно** (не из callback) — иначе wqtt часто не видит «вкл».

При **выключении** вентилятор останавливается сразу. Насос остаётся в **выбеге**, пока тренд подачи не станет стабильным (≥3 мин стабильности, минимум 2 мин выбега, максимум 45 мин).

Если подача **растёт** (в любом режиме, в т.ч. при системе выкл) — насос включается снова (защита от саморазгорания).

## MQTT: насосы / контуры

Брокер по умолчанию (как в прошивке): `m5.wqtt.ru:5374`, prefix `kotel/device1`, user `u_OLTTB0` (пароль — как в настройках MQTT на ESP).

Отключение насоса = запрет контура (`circuitNEnabled=false`). Насос гаснет сразу; при росте подачи защита может снова включить насосы.

Команды (payload: `1`/`0`, `on`/`off`, `enable`/`disable`, `true`/`false`):

- `{prefix}/circuit1/set` — контур 1 / насос 1 (дом)
- `{prefix}/circuit2/set` — контур 2 / насос 2

Статус (retain для контуров):

- `{prefix}/simple/circuit1` — `1` разрешён / `0` отключён
- `{prefix}/simple/circuit2`
- `{prefix}/simple/pump` — фактическое состояние реле насоса 1
- `{prefix}/simple/pump2` — насос 2
- `{prefix}/state` — JSON (`pump`, `pump2`, `circuit1Enabled`, `circuit2Enabled`, …)

Веб: кнопки «Отключить» / «Вкл» на главной → `POST /api/circuits`.

## VPS туннель (доступ с телефона)

В веб-интерфейсе ESP есть раздел `VPS Туннель`:

- `enabled`
- `vpsHost`
- `vpsPort`
- `authToken`
- `remotePort`
- `localTargetPort`
- `publicUrl`
- `tunnelName`

API:

- `GET /api/tunnel/settings`
- `POST /api/tunnel/settings`
- `GET /api/tunnel/frpc-config` (возвращает `frpc.toml`)

### Что запускать на ПК в той же сети с ESP

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File "C:\Tools\frp\sync-and-run-frpc.ps1" -EspBaseUrl "http://<IP_ESP>"
```

Проверка:

```powershell
Get-Process frpc
```

Если процесс есть, туннель работает, и веб ESP доступен по `publicUrl` (например `http://78.17.67.121:18080`).

## Почему без этого нельзя

Если телефон не в домашней Wi-Fi сети, нужен внешний туннель/VPN.  
ESP сам по себе не держит стабильный VPS-туннель для этой схемы — это делает локальный ПК через `frpc`.
