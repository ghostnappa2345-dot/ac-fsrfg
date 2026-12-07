# ac-fsrfg: генерация кадров AMD FSR для Assetto Corsa

Генерация кадров для Assetto Corsa (DX11 + Custom Shaders Patch) на видеокартах **AMD Radeon** через AMD
**FidelityFX Frame Generation**. По выбору можно включить Intel XeFG (экспериментально): 2X, 3X и 4X.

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

Распакуйте архив, запустите `install.bat` и выберите папку Assetto Corsa. В игре подведите мышь к правому краю
экрана и нажмите на логотип AC FSR FG на панели приложений CSP. **Ctrl+F10** включает и выключает генерацию кадров.

## Если не работает

Откройте `<игра>\ac-fsrfg\logs\bridge.log` или запустите `collect-logs.bat` и пришлите архив. Подробности и
решения: [README.md](README.md) (на английском).

## Лицензия и авторы

GPL-3.0 с исключениями open-shaders (`LICENSE`, `EXCEPTIONS.md`), как у оригинала. Оригинал ac-dlssg: flopsy2iqq.
AMD FidelityFX SDK: MIT. Intel XeSS: см. `THIRD_PARTY_NOTICES.txt`. Это не продукт AMD, NVIDIA или Intel.
