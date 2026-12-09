# Flight Radar-D & Clock

**Документация и актуальная прошивка:** [Открыть главный справочник проекта](docs/FIRMWARE_GUIDE_RU.md).

**Веб-прошивка через браузер (ESP32-C3):**
- [Полная прошивка — merged/factory BIN](https://github.com/alisatsyplyarova-art/Flight_Radar_D_Clock_/blob/main/docs/flash-full/index.html)
- [Неполная прошивка — app-only BIN, настройки сохраняются](https://github.com/alisatsyplyarova-art/Flight_Radar_D_Clock_/blob/main/docs/flash/index.html)
- [Документация по всем страницам прошивки](docs/WEB_FLASHERS_RU.md)

Текущая документируемая версия: **1.1.183**. Исправлено дублирование позывного и номера рейса для FR24 Standard API.

- [Скачать ZIP 1.1.183](https://github.com/alisatsyplyarova-art/Flight_Radar_D_Clock_/archive/refs/heads/fix/fr24-flight-number-1.1.183.zip)
- [Исходник 1.1.183](releases/Flight_Radar_D_Clock_1_1_183/Flight_Radar_D_Clock_1_1_183.ino)
- [История изменений 1.1.183](releases/Flight_Radar_D_Clock_1_1_183/CHANGELOG_RU.md)
- [Сборка 1.1.183](releases/Flight_Radar_D_Clock_1_1_183/BUILD_README_RU.txt)

Перед прошивкой смотрите статус проверки в справочнике: наличие исходников в GitHub само по себе не означает, что версия скомпилирована и проверена на устройстве.


## Документация и диагностика линейки 2.1.x

- [Карточка проекта: полное состояние, ограничения и план продолжения](docs/PROJECT_HANDOFF_RU.md)
- [Исходники релиза 2.1.26](https://github.com/alisatsyplyarova-art/Flight_Radar_D_Clock_/tree/release/2.x/releases/Flight_Radar_D_Clock_2_1_26)
- [README 2.1.26](https://github.com/alisatsyplyarova-art/Flight_Radar_D_Clock_/blob/release/2.x/releases/Flight_Radar_D_Clock_2_1_26/README.md)
- [CHANGELOG 2.1.26](https://github.com/alisatsyplyarova-art/Flight_Radar_D_Clock_/blob/release/2.x/releases/Flight_Radar_D_Clock_2_1_26/CHANGELOG_RU.md)

Внимание: `main` и `release/2.x` — отдельные линии релизов. Текущая документируемая версия ветки `main` остаётся 1.1.183; 2.1.26 находится в `release/2.x`. Ссылка на неё добавлена в документацию `main`, без слияния исходников и без изменения прошивки. Для возобновления текущей read-only диагностики сначала откройте `docs/PROJECT_HANDOFF_RU.md`.
