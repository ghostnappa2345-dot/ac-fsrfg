<div align="center">

<img src="docs/logo/ac-fsrfg-banner.png" alt="ac-fsrfg: AMD FSR Frame Generation for Assetto Corsa" width="100%">

[![English](https://img.shields.io/badge/English-1F1F24?style=for-the-badge)](README.md) [![Русский](https://img.shields.io/badge/Русский-1F1F24?style=for-the-badge)](README.ru.md) [![Install](https://img.shields.io/badge/Install-0E9C80?style=for-the-badge&logo=windows&logoColor=white)](docs/INSTALL.ru.md) [![Download](https://img.shields.io/badge/Download-1F1F24?style=for-the-badge&logo=github&logoColor=white)](https://github.com/ghostnappa2345-dot/ac-fsrfg/releases/latest) [![Original mod](https://img.shields.io/badge/Original_mod-ac--dlssg-1F1F24?style=for-the-badge)](https://github.com/flopsy2iqq/ac-dlssg) [![Support](https://img.shields.io/badge/Support-Issues-1F1F24?style=for-the-badge)](https://github.com/ghostnappa2345-dot/ac-fsrfg/issues)
<!-- Add these buttons here once the pages exist (replace the addresses):
[![Nexus Mods](https://img.shields.io/badge/Nexus_Mods-D98F40?style=for-the-badge)](NEXUS_URL) [![OverTake](https://img.shields.io/badge/OverTake-7B2FBE?style=for-the-badge)](OVERTAKE_URL) [![Support on Ko-fi](https://img.shields.io/badge/Support-Ko--fi-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](KOFI_URL)
-->

[![Release](https://img.shields.io/github/v/release/ghostnappa2345-dot/ac-fsrfg?color=19C2A0)](https://github.com/ghostnappa2345-dot/ac-fsrfg/releases/latest) [![Downloads](https://img.shields.io/github/downloads/ghostnappa2345-dot/ac-fsrfg/total?color=19C2A0)](https://github.com/ghostnappa2345-dot/ac-fsrfg/releases) ![AMD Radeon RX 6000+](https://img.shields.io/badge/AMD_Radeon-RX%206000%2B-ED1C24?logo=amd&logoColor=white) [![License: GPL-3.0](https://img.shields.io/badge/license-GPL--3.0-blue)](LICENSE) [![Fork of ac-dlssg](https://img.shields.io/badge/fork_of-ac--dlssg-19C2A0)](https://github.com/flopsy2iqq/ac-dlssg)

Генерация кадров AMD FidelityFX для **Assetto Corsa** с **Custom Shaders Patch**, для Radeon RX 6000 и новее.

</div>

Генерация кадров для Assetto Corsa (DX11 + Custom Shaders Patch) на видеокартах **AMD Radeon** через AMD
**FidelityFX Frame Generation**. По выбору можно включить Intel XeFG (экспериментально): 2X, 3X и 4X.
Для 3X и 4X мод сам разблокирует в памяти `libxess_fg.dll` (`xefg_unlock=1` в `ac-fsrfg.ini`, по умолчанию):
только сборку 1.3.1.78, файл на диске не меняется; подробности в английском README.

**Это форк [ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg) автора [flopsy2iqq](https://github.com/flopsy2iqq)**
(GPL-3.0), портированный на AMD. Мост DX11 -> DX12, приложение камеры CSP и логика захвата кадров принадлежат
flopsy2iqq. Здесь NVIDIA Streamline / DLSS-G заменены на AMD FFX API. Исходный код открыт, лицензия та же,
GPL-3.0. **Если у вас видеокарта NVIDIA RTX, используйте оригинал:
[ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg).**

## Требования

- Windows 10/11, AMD Radeon RX 6000 или новее.
- Assetto Corsa с актуальным CSP, режим DX11, оконный или безрамочный. Сглаживание (MSAA) должно быть выключено.
  Не поддерживаются: эксклюзивный полный экран, HDR, MSAA, VR.
- В CSP должен быть включён апскейлер DLSS. На Radeon его даёт OptiScaler (установите его как `WINMM.dll`).
  Собственную генерацию кадров OptiScaler выключите: в `OptiScaler.ini`, раздел `[FrameGen]`, поставьте
  `FGInput = auto` и `FGOutput = auto`.

## Установка

Пошаговая инструкция с настройками OptiScaler и Content Manager: [docs/INSTALL.ru.md](docs/INSTALL.ru.md).
Кратко: распакуйте архив, запустите `install.bat` и выберите папку Assetto Corsa. В игре подведите мышь к правому краю
экрана и нажмите на логотип AC FSR FG на панели приложений CSP. **Ctrl+F10** включает и выключает генерацию кадров.

## Если не работает

Откройте `<игра>\ac-fsrfg\logs\bridge.log` или запустите `collect-logs.bat` и пришлите архив. Подробности и
решения: [README.md](README.md) (на английском).

## Лицензия и авторы

GPL-3.0 с исключениями open-shaders (`LICENSE`, `EXCEPTIONS.md`), как у оригинала. Оригинал ac-dlssg: flopsy2iqq.
AMD FidelityFX SDK: MIT. Intel XeSS: см. `THIRD_PARTY_NOTICES.txt`. Это не продукт AMD, NVIDIA или Intel.
