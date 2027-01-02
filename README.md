# LanVid Sender `v6.5.1` — 9-Канальний Передавач Камер, Карт Захоплення та Екрана (`ULLC v12.2` / `LVSP v1`)

[![Suite Release](https://img.shields.io/badge/LanVid_Suite-v6.5.1-0A84FF?style=flat-square&logo=github)](https://github.com/Manul02-NDN/lanvid/releases/latest)
[![Codec](https://img.shields.io/badge/ULLC_v12.2-Low--Latency_TX-2EA043?style=flat-square)](https://github.com/Manul02-NDN/ullc-codec)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue?style=flat-square)](LICENSE)

> **English Summary:** **LanVid Sender** (shipped in **LanVid & CrossLink Studio Suite v6.5.1**) is a cross-platform (`Windows x64`, `macOS arm64`, `Linux x86_64`) multi-camera capture and ultra-low-latency LAN video/audio transmitter broadcasting up to **9 simultaneous physical HDMI/SDI/UVC capture sources or screen regions** over `ULLC v12.2` and `LVSP v1` directly to `obs-lanvid` and `LanVid Monitor`, complete with reverse 3-state `Tally`, companion 48 kHz stereo audio, Loopback Guard, and `SSE4.2+` CPU compatibility.

**LanVid Sender** — студійний багатоканальний передавач фізичних камер (HDMI/SDI карти захоплення, USB UVC камери, PTZ) та екрана робочої станції по локальній мережі наднизької затримки зі складу **[LanVid & CrossLink Studio Suite v6.5.1](https://github.com/Manul02-NDN/lanvid/releases/latest)**.

---

## Завантаження готових інсталяторів (`Suite v6.5.1`)

- **Windows x64 (`SSE4.2+` / `AVX2`):** **[`LanVid-Suite-Windows-x64-Setup.exe`](https://github.com/Manul02-NDN/lanvid/releases/latest/download/LanVid-Suite-Windows-x64-Setup.exe)** (`LanVidSender.exe`, `lanvid_sender_core.dll`, `lanvid_sender_cli.exe`)
- **macOS (`arm64`) / Linux (`x86_64`):** **[`LanVid-Suite-macOS.pkg`](https://github.com/Manul02-NDN/lanvid/releases/latest/download/LanVid-Suite-macOS.pkg)** · **[`lanvid-suite_amd64.deb`](https://github.com/Manul02-NDN/lanvid/releases/latest/download/lanvid-suite_amd64.deb)**

---

## Ключові можливості

- **До 9 одночасних передавачів у сітці `3×3` / `2×2` / `Solo`:** асинхронне захоплення `Windows Media Foundation` (`NV12 / YUY2 / RGB32` із гарячим перепідключенням USB/HDMI `< 0.5 с`), `Linux V4L2 MMAP`, `macOS AVFoundation` та генератор тестових таблиць `SMPTE Color Bars`.
- **Два нативні протоколи передачі (`ULLC v12.2 Auto-Discovery` та `LVSP v1 Push`):** автоматична поява кожного активного слота в **OBS Studio (`obs-lanvid`)** та **LanVid Monitor**, балансування кодування між кількома GPU з прозорим переходом на CPU `SSE4.2 / AVX2` на бюджетних машинах.
- **Захист `Loopback Guard` та зворотний `Tally`:** автоматична фільтрація віртуальних камер `LanVid Cam 1..9` від випадкової петлі зворотного зв'язку, прийом статусу `STBY / PVW / PGM ON AIR` від OBS Studio та поканальний супровід 48 кГц стереозвуку з регулюванням чутливості й VU-метрами.
- **Український та англійський інтерфейс:** миттєве додавання камер безпосередньо з головного мультиперегляду, темна й світла студійні теми, повна підтримка кириличних `UTF-16` конфігурацій (`lanvid::fs`).

---

## Збірка з вихідного коду

```powershell
cmake -S . -B build-win64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DLVS_BUILD_UI=ON
cmake --build build-win64 --config Release --parallel
ctest --test-dir build-win64 --output-on-failure
```

## Ліцензія
100% **[MIT License](LICENSE)**.
