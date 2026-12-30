# STATUS — WVC (памятка для агентов и разработчиков)

_Обновлено: 2026-12-30. Проверено по ветке `main` (последний коммит `9b3a684`, 2026-12-08, версия 0.18.2)._

## Назначение
**WVC — Windows Virtual Camera**: виртуальная веб-камера «WVC Camera» для Windows 10/11 (Zoom, Telegram,
Discord, браузеры) без OBS. Показывает область экрана, окно, настоящую веб-камеру или **телефон** как камеру;
есть сцены/источники в стиле OBS, переходы, картинка-в-картинке, обработка на видеокарте, передача звука
программы в VB-CABLE. В комплекте Android-приложение **WVC Phone** (телефон как источник по Wi-Fi или USB).

## Стек
- Windows: C++17 (Win32 API, без фреймворков), CMake ≥ 3.20, MSVC со статическим CRT; Direct3D 11 + HLSL (fxc из Windows SDK), DXGI Desktop Duplication, Windows Graphics Capture (C++/WinRT, `wgc.cpp` — C++20), Media Foundation (веб-камера, H.264), WASAPI, WinHTTP.
- Камера: DirectShow-фильтр на базе [tshino/softcam](https://github.com/tshino/softcam) (MIT), переименован (свой CLSID/имя) — `third_party/softcam`.
- Android: Kotlin, CameraX, MediaProjection, MediaCodec (AVC); `minSdk` 26, `targetSdk` 34.

## Карта файлов
- `CMakeLists.txt` — цели: `baseclasses`, `softcamcore` (static), `wvccam` (DLL: `WVCCam.dll` x64 / `WVCCam32.dll` x86), `WVC.exe` (только x64, + генерация шейдеров `gpu_vs.h`/`gpu_ps.h`).
- `app/common.h` (800 стр.) — общие типы, модель, версия (`WVC_VERSION`, стр. 43–45).
- `app/ui_main.cpp` (4474) — главное окно, сцены/источники, трей; `ui_props.cpp` — свойства источников; `ui_settings.cpp` — настройки; `ui_form.h`, `docks.cpp` — панели.
- `app/inputs.cpp` (3189) — источники: веб-камера (MF/DirectShow, режимы, watchdog), телефон, окна/экран.
- `app/render.cpp`, `gpu.cpp` + `gpu.hlsl` (GPU-путь 0.18), `fastimg.cpp` (ресемплер/YUV), `transition.cpp` (переходы), `capture.cpp` (GDI/DXGI), `wgc.cpp` (WGC), `h264.cpp` (декодер телефона).
- `app/audio.cpp` — звук программы/микрофона → VB-CABLE; `log.cpp` — журнал; `crash.cpp`/`report.cpp` — дампы и отчёты; `update.cpp` — проверка обновлений; `undo.cpp` — undo/redo; `model.cpp` — сохранение сцен/настроек.
- `third_party/softcam/src/softcamcore/` — DirectShow-камера, общий кадровый буфер, `Watchdog`, `WvcLog`.
- `android/app/src/main/java/com/wvc/phone/` — `MainActivity`, `StreamService`, `FrameServer` (TCP-сервер), `Net` (UDP-поиск), `CameraSource`, `ScreenSource`, `AvcEncoder`.
- `docs/PHONE-PROTOCOL.md` — протокол телефон ↔ WVC (v2: JPEG `WVCF` + H.264 `WVCH`, TCP 47800, UDP-поиск 47801, USB через `adb forward`).
- `docs/README-RU.txt` — инструкция пользователя и «Что нового» по версиям (кладётся в zip как README.txt).

## Сборка
- Только Windows + Visual Studio (MSVC) + Windows SDK (нужен `fxc.exe`, иначе CMake падает с FATAL_ERROR):
  ```
  cmake -S . -B build64 -A x64   && cmake --build build64 --config Release   # WVC.exe + WVCCam.dll
  cmake -S . -B build32 -A Win32 && cmake --build build32 --config Release   # WVCCam32.dll для 32-битных программ
  ```
- Android: `cd android && gradle assembleDebug` (Gradle 8.9, Java 17; в репозитории нет gradle wrapper).
- CI: `.github/workflows/build.yml` на push в `main` → собирает x64/x86 + adb из Platform-Tools + APK и **пересоздаёт** prerelease `latest` (`WVC.zip`, `WVC-Phone.apk`); публикует только если коммит всё ещё HEAD `main`. `WVC.pdb` — отдельный артефакт для разбора крэшей.
- Последний коммит `9b3a684` собирается успешно; промежуточные `6508adc`, `59ddce9` падали (исправлены следующими коммитами).

## Что сделано (по истории)
0.6–0.7 рамки/PiP/переходы/второй экран → 0.8–0.9 телефон (Wi-Fi, USB через adb) → 0.10–0.11 сцены как в OBS, H.264 с телефона → 0.12 переходы, undo/redo, журнал, проверка обновлений → 0.13 DXGI-захват, 24–60 к/с → 0.14 надёжный старт камеры в Zoom → 0.15 нет «висящего» WVC.exe, перезапуск камеры, режимы 60 к/с → 0.16 звук → VB-CABLE → 0.17 журнал на всю программу, pdb → 0.18 обработка на видеокарте, WGC → 0.18.1/0.18.2 фиксы падений с телефоном и зависаний при смене режима камеры, hang-дамп.

## Незавершённое / известные проблемы
- `README.md:6` ссылается на `app/main.cpp` — такого файла нет (теперь `app/ui_main.cpp` и др.); README отстал от кода.
- Версия Android-приложения не обновлялась: `android/app/build.gradle.kts:15` — `versionName "0.13"` (versionCode 6), при десктопе 0.18.2.
- Ограничения звука (`docs/README-RU.txt:136-140`): браузер захватывается целиком со всеми вкладками; задержка звука ~50–100 мс; DRM-звук может прийти тишиной; захват программы требует Windows 10 2004+.
- DXGI-захват не работает для монитора на другой видеокарте → откат на GDI (`app/capture.cpp:133`, `app/gpu.cpp:878`).
- Звука с телефона нет (протокол передаёт только видео, `docs/PHONE-PROTOCOL.md`).
- Явных TODO/FIXME в коде нет; автотестов нет.
- Очень крупные файлы (`ui_main.cpp` 4.5k, `inputs.cpp` 3.2k строк) — рефакторинг не делался.

## Связанные репозитории
- Апстрим камеры: tshino/softcam (MIT) — вендорен, правки локальные.
- С другими репозиториями Finn013 кодовой связи нет.

## Соглашения / подводные камни
- Сообщения коммитов: префикс версии (`0.18.2: …`), часто по-русски. При выпуске — поднять `WVC_VERSION`/`WVC_VERSION_NUM`/`WVC_VERSION_PATCH` в `app/common.h`: CI берёт версию оттуда, а проверка обновлений (`app/update.cpp`) сравнивает её с релизом `latest`.
- DLL камеры грузится внутрь Zoom/Telegram/браузеров → статический CRT обязателен, падение DLL роняет чужую программу.
- Макрос Windows `small` конфликтует с именами переменных (уже ловили дважды) — не называть переменные `small`.
- `wvc-debug.keystore` закоммичен намеренно: APK подписан постоянным debug-ключом, чтобы обновления ставились поверх.
- Протокол телефона версионирован; сохранять обратную совместимость v1 (JPEG) ↔ v2 (H.264).
- Все пользовательские тексты — на русском.
