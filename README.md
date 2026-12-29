# BeamMP Private Fork

Независимый приватный форк **BeamMP** (`server/`, `launcher/`, `client/`) под сервер на **Ubuntu 24.04 x86_64** или **Windows x64** (до 5 человек; удобно и для локального теста / Radmin VPN) и клиентов на **Windows x64**. Лицензия: **AGPL-3.0** (см. [LICENSE](LICENSE)).

## Что изменено относительно официального BeamMP

- **Полная независимость от бэкенда BeamMP:**
  - `server/`: убраны обязательный `AuthKey`, heartbeat и запросы к `backend.beammp.com` / `auth.beammp.com` (`/pkToUser`). Вместо них — простой вход по нику (валидация длины и спецсимволов) + опциональный `Password` в `ServerConfig.toml`.
  - `launcher/`: минимальный **GUI-лаунчер на Dear ImGui + DirectX 11** (`BeamMP-Launcher.exe`, без консоли; `--console` для отладки):
    - вкладка **«Подключение»** — Direct Connect (`IP`, `Порт`, `Пароль`, вставка `IP:Порт` прямо в поле `IP`) + **«Избранное»** (закладки, сохраняются в `Launcher.cfg`);
    - вкладка **«Настройки»** — `Никнейм` (валидация `1–32` без `:,;`), `Папка модов` (диалог выбора и открытие в Проводнике), галочка `Проверять обновления при запуске`, сохранение `Launcher.cfg` и открытие `Launcher.log`;
    - при клике **«Подключиться»** открывается стандартное стартовое меню `BeamNG.drive.exe` (выбор DX11/DX12/Vulkan как обычно), после чего лаунчер шлёт пакет автоподключения `'J'` и игра сама заходит на сервер; закрытие игры не закрывает лаунчер.
  - Убраны логин через `auth.beammp.com`, `CheckLocalKey()`, старое автообновление, `CheckName()` (переименование exe) и `CheckThumbprint()`. Локальный `BeamMP.zip` рядом с лаунчером автоматически копируется в `mods/multiplayer/BeamMP.zip` (с проверкой SHA-256). Убран `abort()` при пакете `Zp > 500` байт (теперь только предупреждение при `> 1400` байт).
- **0 МБ тяжёлых модов на VPS (строгий манифест `mods.json`):**
  - `server/src/TResourceManager.cpp` поддерживает записи `mods.json` с `"external": true` / `"protected": true` **без физических `.zip`-файлов на диске сервера**.
  - Клиенты держат `.zip`-архивы локально в папке `Resources/` рядом с лаунчером. При заходе лаунчер сверяет SHA-256 каждого мода; если архив отсутствует или устарел — выводит точное имя файла и ожидаемый хэш.
  - Мелкие скрипты (например, `WHSDTraffic.zip`) можно по-прежнему класть в `Resources/Client/` на VPS для автодокачки.
- **Клиент (`client/`):**
  - Исправлен баг области видимости `connectRetryTimer` в `MPGameNetwork.lua`.
- **Этап 2 — сеть, часы, бинарный UDP `'Zb'` и дрифт-тюнинг:**
  - Синхронизация часов по серверному пакету `'t'` (`GetServerTimeMS`) с NTP-фильтром по минимальному RTT (окно 8 сэмплов).
  - Компактный **84-байтный бинарный пакет `'Zb'`** по UDP (`BinaryPosPacket`, **безусловно включён**, легаси `'Zp'`/`useBinaryPos = false` удалён) вместо ~280-байтного JSON `'Zp'`, с монотонным `seq`, `kind`, `ownerId`, `generation`, флагом телепорта и **полным состоянием** руля, газа, тормоза, сцепления, ручника и стоп-сигналов (поворотники, фары, передачи и гудок остаются надёжными на TCP без конфликтов; в TCP `'Vi'` основные оси `s/t/b/p/c` всегда пропускаются).
  - Настраиваемая частота отправки `positionSyncHz` (по умолчанию **60 Гц**, диапазон 20–100).
  - Адаптивный 4-слотовый jitter-буфер на каждого соседа (вместо двойного JSON `POSSMOOTHER`), демпфирование квадратичного члена `0.5·acc·t²` при высоком `|rvel|` в `positionVE.lua`, `maxPredictAhead = 0.18 с`, `packetTimeout = 0.35 с`, временной reset settle **`0.12 с`** (мягкая коррекция после `0.12 с` и `>= 2` кадров) и окно сброса `0.05 с` в `MPVehicleGE.lua`.
  - Живая телеметрия в `MPDebug.showUI()`: статус часов, RTT, offset, send Hz, а также таблица по каждой машине (`Hz`, `Jitter`, `Loss%`, `Buf`, `Kind/Gen/RTT`).
- **Этап 3 — задел под трафик и автообновление:**
  - **Unreliable UDP-события для Lua-плагинов:** `TriggerServerEventUnreliable(name, data)` (клиент) и `MP.TriggerClientEventUnreliable(playerId, name, data)` (сервер) — до `1200` байт летят по UDP (буфер приёма на сервере расширен до `2048` байт), крупнее автоматически падают на TCP.
  - **Метаданные сущности:** `MP.SetVehicleMeta(pid, vid, "player"|"traffic"|"prop", ownerId, generation)` и `MP.GetVehicleMeta(pid, vid)`.
  - **Проверка обновлений с GitHub Releases (в стиле Antigravity):** опциональные поля `"AutoUpdate"` (`false` по умолчанию в коде, `true` в шаблоне `templates/Launcher.example.cfg`) и `"UpdateRepo"` (`"justik13/beammp-private-fork"`) в `Launcher.cfg` + job `release` в CI по тегам `v*`. При запуске лаунчер только асинхронно проверяет `releases/latest` (без тихого скачивания и перезапуска) и показывает компактную кнопку **«Обновить»** справа вверху на строке вкладок, только если вышла новая версия. По клику скачивает `BeamMP.zip` + `BeamMP-Launcher.exe`, проверяет HTTP `2xx` и сигнатуры `PK`/`MZ`, откладывает замену при запущенной игре и делает откат при ошибке. Версия вшита через `LAUNCHER_RELEASE_TAG` (`ReleaseTag.h`, без `version.txt`).
  - Удалены неиспользуемые `HTTP::Post`, `HTTP::Download`, `HTTP::StartProxy`, `ProxyPort`, `LinuxPatch`, `CheckName`, `CheckThumbprint`, `VerifySignature`, `CheckForUpdates`, `THeartbeatThread`, `AuthKey`, `[Misc]` и JSON fallback `applyPos`.
- **`v1.0.0`–`v1.1.0` — протокол `fork-1`, аудит безопасности, стабильность и чистка легаси:**
  - **Рукопожатие `fork-1` и защита пароля:** обязательная проверка версии протокола (`fork-1`), `SHA-256` challenge-response аутентификация по одноразовому `nonce` (пароль больше никогда не передаётся по TCP открытым текстом) и per-IP rate-limit (`5` ошибок за `60 с` → блокировка на `60 с`, проверяется до чтения `VC`). В `BeamMP-Server --version` выводится тег релиза и версия протокола (`BeamMP-Server v3.9.4 (<tag>, proto fork-1)`).
  - **Сервер (`server/`):** лимит TCP-заголовка до аутентификации (`4096` B через `IsAuthenticated()`) и запрет `ABG:`-распаковки до аутентификации (`ABG:` в `GlobalParser` только для UDP); сериализация TCP-отправок через `mTCPSendMutex` и безопасное закрытие сокета в `~TClient()` (без fd-reuse); жёсткая проверка `SendFile` (файл обязан быть в `mods.json`, без `protected`, `is_regular_file` + `weakly_canonical` внутри `Resources/Client`, сплит `1 MiB` на Windows, disconnect при ошибке `open()` на Linux); регистронезависимый `.zip` и атомарная запись `mods.json` (`RefreshFiles`/`SetProtected`) и `ServerConfig.toml` (`FlushToFile`); потокобезопасность `TClient`/`TPPSMonitor`/`TResourceManager`/`TLuaEngine` (исправлен дедлок `mLuaEventsMutex`/`mLuaStatesMutex` и dangling ref в `Lua_HttpCreateConnection`); `std::memcpy` вместо `reinterpret_cast` в `TNetwork.cpp`; async-signal-safe `UnixSignalHandler`; ограничение ID (`< 255`), лимиты `Zb`-карт и проверка `std::isfinite`; `SIO_UDP_CONNRESET` на Windows; явная линковка `ZLIB::ZLIB`; вычищены `THeartbeatThread`, `'D'`, `'I'`, `HashPassword`, `AuthKey`, `[Misc]` и `UpdateCheck`.
  - **Лаунчер (`launcher/`):** локальный игровой прокси `SetupListener()` слушает строго `127.0.0.1` (порт `< 65535`); автообновлятель (`HTTP::Get`) работает только по HTTPS (`CURLOPT_MAXREDIRS = 5`, лимит `64 MiB`, RAII `CURL*`), проверяет доверенные хосты GitHub Releases, делает бэкап `BeamMP.zip.bak` с откатом при ошибке замены exe и ждёт `gUpdateSwapMutex` перед `ExitProcess(0)`; динамический буфер `GetModuleExePathW()` для длинных путей; фикс `BeamNG.cpp` (`achKey`, `CheckVer`, без `exit(2)`); проверка границ `GetServerInfo` (`<= 1 MiB`) и `TCPRcv` (`<= 100 MiB`); цикл `RecvExact`/`SendExact`; бинарное чтение и атомарная запись `.tmp` + `fs::rename` для `Launcher.cfg`, `mods/db.json` и `Resources/mods.json`; поддержка Unicode `argv` и UTF-8 `Logger`; потокобезопасный `getaddrinfo`/`inet_ntop`; жёсткий якорь в `IsAllowedLink`; кнопка **«Копировать»** в блоке ошибок GUI (UTF-8 → UTF-16) и кнопка **«Обновить»** справа вверху.
  - **Клиент (`client/`):** безусловный бинарный `'Zb'` (удалён fallback `'Zp'`/`useBinaryPos`), буферизация `partial_header` (1–3 байта) + лимит `100 MiB` + skip `len == 0` в `MPNetworkHelpers.receive`, ограниченный outbox (`4 MiB`) для частичной отправки TCP; сброс `0.12 с` settle (`>= 2` кадров), `packetTimeout = 0.35 с`, окно ресета `0.05 с` в `MPVehicleGE.lua`; защита деления на ноль на паузе (`simSpeedReal <= 0`), фиксы `noCounterVelocity`, `forceResetTp`, `MPDebug` (OOB/KB/s/`var.refresh_time`) и `MPVehicleGE` (`lastResetTime`, `isFinite`/quat norm); переиспользование `ffi.new`-буферов, полные NaN/Inf-фильтры, `updateUiTimer` `0.016s`.
  - **Спецификация протокола:** полная документация сетевых форматов (`fork-1`, `'Zb'`, `'t'`, `'u'`, `'J'`, `mods.json`, `SendFile`) — см. [docs/PROTOCOL.md](docs/PROTOCOL.md).
- **`v1.1.1` — чистое завершение работы сервера (Windows / POSIX):**
  - Исправлен краш при завершении `BeamMP-Server` по команде `exit` и сигналам Ctrl+C (`0xC0000005` / `0xC0000008` на Windows из-за гонки отсоединённых TCP/UDP-потоков и самоблокировки `Commandline`): добавлен кроссплатформенный `RequestGracefulShutdown()` / `ProcessPendingSignals()` (вызов остановки из основного цикла), корректное закрытие `mTCPAcceptor` и `mUDPSock` (под `mUDPSendMutex`), `join()` для `mTCPThread`/`mUDPThread` (с защитой от self-join) и ожидание активных `Identify`-потоков.
- **`v1.1.2` — остановка `BufferedBackend` при открытом piped `stdin`:**
  - Исправлено зависание `BeamMP-Server` при завершении, когда `stdin` остаётся открытым (без EOF): состояние читающего потока вынесено в `shared_ptr`, добавлен lock-free `request_stop()`, неблокирующее ожидание ввода (`poll()` на POSIX, `PeekNamedPipe` на Windows) и безопасное завершение/отсоединение потока в деструкторе (`CancelSynchronousIo` на Windows); убран дубль лога остановки.
- **`v1.1.3` — автодокачка `BeamMP.zip` (достаточно одного `.exe`):**
  - Если `BeamMP.zip` отсутствует рядом с `BeamMP-Launcher.exe`, лаунчер автоматически скачивает его с GitHub Releases (сначала по точному тегу `LAUNCHER_RELEASE_TAG`, при неудаче — с `releases/latest`), проверяет размер и сигнатуру `PK`, атомарно записывает через `BeamMP.zip.boot.tmp` (под `gClientZipMutex` → `gUpdateSwapMutex`, чтобы не конфликтовать с обновлением) и при нажатии «Подключиться» дожидается загрузки перед запуском игры. Если `BeamMP.zip` уже лежит рядом — сетевые запросы не делаются.
- **`v1.1.4` — исправления по итогам живого теста в BeamNG.drive `0.41`:**
  - `Gui.cpp`: добавлен диапазон символов пунктуации `0x2010–0x2027` (`—`, `–`, `…`, `•`) и `0x0020–0x00FF` (`«»`), чтобы тире не отображалось как `?`.
  - `VehicleEvent.cpp`: `UUl()` теперь дублирует непустые ошибки отключения (например, отсутствующий мод) в красный блок ошибок самого лаунчера (`SetUiStatus`).
- **`v1.1.5` — полный отказ от FFI pointer arithmetic в `positionGE.lua`:**
  - Заменены буферы с `+ 1`/`+ 9` на упакованную структуру `TimeSyncReqPacket` (`11` B) и `ffi.copy(recvPkt, "Z" .. rawData, PKT_SIZE)`, так как LuaJIT в BeamNG `0.41` отклоняет `+` на `uint8_t*` cdata; подтверждено `0` исключений Lua и `0` ошибок MP в живой игре.
- **`v1.1.6` — комплексные исправления по итогам контраудита:**
  - **Лаунчер (`launcher/`):** исправлена регрессия `'E'` → `UUl()` (события плагинов больше не ломают статус GUI); добавлена проверка `FromServer == ToServer` и опкодов в `UDPRcv` + `SIO_UDP_CONNRESET`; исправлены `GetGamePath()` (ошибочная вложенность `startup.ini` + UTF-8 `--user-path` + BOM + мьютекс) и `GetGameDir()` (путь без `\`); ускорено SHA-256 хеширование (`1 MiB` буфер), добавлен пропуск уже совпадающих модов в `mods/multiplayer/`, запрет перезаписи `BeamMP.zip` сервером и снятие лимита `2 GiB` для внешних 0-MB карт; в апдейтере добавлены проверка `CURLINFO_EFFECTIVE_URL`, верификация `SHA256SUMS.txt`, безопасный `ExitProcess(0)` в `URelaunch()`, блокировка кнопок подключения при скачивании, динамический путь к шрифтам Windows, `GetBP()` в `Logger.cpp` и `port <= 65534`.
  - **Сервер (`server/`):** исправлен порядок разрушения `~StateThreadData()` / `~TLuaEngine()` (плюс `lua_close` и снятие отравления `Application::mShutdown` в doctest), порядок разрушения `TConsole` (`mLogFileStream` до `mCommandline`), `is_interactive()` (`&&` в `windows_impl.cpp`), dual-completion `ReadSocketWithTimeout` без UAF, отмена pre-auth сокетов и POSIX join-before-close на shutdown, проверка shutdown/disconnect в Linux `sendfile`, атомарный `TPPSMonitor` без деления на ноль, лимит `64 KiB` на UDP `"ABG:"` и `'N'`, `BEAMMP_PASSWORD` из env не записывается в `ServerConfig.toml`, `MP.SetVehicleMeta` принимает строки и `0/1/2`, а юнит-тест `TClient::AcceptPositionSeq` проверяет реальный класс.
  - **Клиент (`client/`) и инструменты (`tools/`, CI):** `positionGE.lua` переведён на 8-слотовый буфер с передачей `playoutServerMs = getServerTimeMs() - targetBufMs` (убран конфликт буфера с `directPredict`), выдачей одного свежего снимка в mailbox, нормализацией кватернионов, `pcall`-защитой `ffi.cdef`, чисткой `clearVehicle`/`markTeleport` из `MPVehicleGE.lua` и защитой `setPing`; в `positionVE.lua` исправлен расчёт `remoteData.acc` при slow-mo и на первом пакете; в `MPCoreNetwork.lua` / `MPGameNetwork.lua` добавлен таймаут `isConnecting` и nil-защиты; в CI добавлены `permissions: contents: read`, post-strip `--version` и публикация `SHA256SUMS.txt`.

## Структура репозитория

- `server/` — форк `BeamMP-Server` (C++20 + Lua 5.3) с завендоренными `deps/commandline`, `deps/toml11`
- `launcher/` — форк `BeamMP-Launcher` (C++20, Windows)
- `client/` — форк клиентского Lua-мода `BeamMP`
- `docs/` — [PROTOCOL.md](docs/PROTOCOL.md) (спецификация протокола `fork-1`)
- `templates/` — готовые шаблоны `ServerConfig.example.toml`, `Launcher.example.cfg`, `beammp.service` (systemd) и `README-FRIENDS.txt` (памятка для друзей)
- `tools/gen_manifest.py` — генератор `mods.json` с SHA-256 для VPS
- `tools/pack_client.py` — сборщик `dist/BeamMP.zip`
- `.github/workflows/build.yml` — сборка Linux/Windows-сервера, Windows-лаунчера, `BeamMP.zip` и `SHA256SUMS.txt` в GitHub Actions

## Готовые сборки (GitHub Releases)

Актуальные бинарники (`BeamMP-Server-ubuntu24.04-x86_64`, `BeamMP-Server-win64.exe`, `BeamMP-Launcher.exe`, `BeamMP.zip`, `gen_manifest.py`) публикуются в разделе **Releases** репозитория:
https://github.com/justik13/beammp-private-fork/releases

Для теста на Windows / Radmin VPN достаточно скачать `BeamMP-Server-win64.exe`, положить рядом `ServerConfig.toml` и запустить (порт `30814` TCP+UDP).

## Запуск сервера на VPS (Ubuntu 24.04 x86_64)

```bash
sudo apt update && sudo apt install -y liblua5.3-0
mkdir -p ~/beammp/Resources/Client ~/beammp/Resources/Server
# Скопируйте бинарник BeamMP-Server в ~/beammp/ и дайте права:
chmod +x ~/beammp/BeamMP-Server
# Первый запуск сгенерирует ServerConfig.toml:
cd ~/beammp && ./BeamMP-Server
```

В `ServerConfig.toml` (можно скопировать [templates/ServerConfig.example.toml](templates/ServerConfig.example.toml), раздел `[General]`):
```toml
Port = 30814
Private = true
MaxPlayers = 8
MaxCars = 5
Password = "ваш_пароль_или_пусто"
Map = "/levels/whsd/info.json"
ResourceFolder = "Resources"
```

Не забудьте открыть порт **`30814` TCP и UDP** в фаерволе (`ufw allow 30814/tcp && ufw allow 30814/udp`). Для автозапуска как службы используйте готовый юнит [templates/beammp.service](templates/beammp.service) (рассчитан на `/opt/beammp`, команды установки — в комментариях файла).

## Генерация манифеста модов (`0 МБ` на VPS)

На вашем ПК (где лежат все `.zip` моды):
```bash
python tools/gen_manifest.py "E:\BMP\server\Resources\Client" --out dist/mods.json
```
*(Если какой-то мелкий мод нужно оставить на VPS для автодокачки, добавьте `--auto-download WHSDTraffic.zip`.)*

Полученный `mods.json` залейте на VPS в `~/beammp/Resources/Client/mods.json`. Сами `.zip`-файлы заливать на VPS не нужно — скиньте их друзьям (Яндекс.Диск / торрент / архив).

## Настройка папки для друзей (Windows)

Соберите одну папку для раздачи:
```text
BeamMP-Private/
├── BeamMP-Launcher.exe   (артефакт build-launcher-windows; сам докачает BeamMP.zip при первом запуске)
├── BeamMP.zip            (необязательно класть вручную — скачается автоматически с GitHub)
├── Launcher.cfg
├── README-FRIENDS.txt    (шаблон templates/README-FRIENDS.txt)
└── Resources/            (сюда друзья закидывают полученные от вас .zip моды)
```

Пример `Launcher.cfg` (обычно создавать вручную не нужно — всё правится в GUI-лаунчере; шаблон [templates/Launcher.example.cfg](templates/Launcher.example.cfg)):
```json
{
    "Port": 4444,
    "Nickname": "Player",
    "ServerPassword": "",
    "AutoUpdate": true,
    "UpdateRepo": "justik13/beammp-private-fork",
    "CachingDirectory": "./Resources",
    "LastIP": "",
    "LastPort": 30814,
    "Bookmarks": []
}
```
Запуск: открыть `BeamMP-Launcher.exe`, ввести IP/порт/пароль (или выбрать закладку) и нажать **«Подключиться»**. Откроется стандартное меню запуска `BeamNG.drive.exe` (выбор DX11/DX12/Vulkan), после чего игра автоматически зайдёт на сервер.

## Сборка

На этом ПК нет локального C++-тулчейна (`cmake`/MSVC/`vcpkg`), поэтому сборка настроена в GitHub Actions (`.github/workflows/build.yml`) с кэшированием бинарных архивов `vcpkg` через `actions/cache@v4`:
- `build-server-ubuntu24`: собирает `BeamMP-Server` под Ubuntu 24.04 со встроенным `SERVER_RELEASE_TAG` и прогоняет `BeamMP-Server-tests`
- `build-server-windows`: собирает статический `BeamMP-Server-win64.exe` со встроенным `SERVER_RELEASE_TAG` и прогоняет `BeamMP-Server-tests.exe`
- `build-launcher-windows`: собирает статический `BeamMP-Launcher.exe` со встроенным `LAUNCHER_RELEASE_TAG`
- `pack-client`: пакует `dist/BeamMP.zip`
- `release`: по тегам `v*` публикует все 5 файлов в GitHub Releases

Локально:
```bash
python tools/pack_client.py
```

## Лицензия

Проект является модифицированной версией BeamMP и распространяется по лицензии **AGPL-3.0**. При передаче сборок другим игрокам держите исходники вашей изменённой версии доступными для них (например, в GitHub-репозитории).
