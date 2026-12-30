# HanOS-Apps — Resmi Uygulama Mağazası / Official App Store

## 🇹🇷 Türkçe
**HanOS-Apps**, **ESP32-S31-Korvo-1** (Linux 7.3.9 riscv32 + LVGL 9.6.1) üzerinde çalışan **HanOS** işletim sisteminin sunucusuz **HanStore** uygulama ve eklenti mağazasıdır.

### Mağaza Uygulamaları (HanOS SDK ABI v1)
- **DOOM (`v1.2.0`):** ESP32-S31 PPA SRM donanım ölçeklemeli **800×480 tam ekran** DOOM Shareware (Episode 1) — Klavye, Fare ve Xbox kontrolcü desteği.
- **NES (`v1.1.0`):** 60 FPS **800×476 tam ekran** NES emülatörü — 16 kHz ES8389 ses, 2 kişilik kontrolcü ve telifsiz homebrew ROM seçici (`/root/Games/NES`).
- **Minesweeper (`v1.0.1`):** Klasik 9×9 mayın tarlası (`.so` eklenti).
- **Tetris (`v1.0.0`):** Ghost-piece, yüksek skor, dokunmatik + klavye + gamepad desteği (`.so` eklenti).
- **LED Control (`v1.2.1`):** 24 renkli WS2812 RGB palet, R/G/B mikser, Gökkuşağı ve çekirdek tetikleyici (`.so` eklenti).
- **I2C Scan (`v1.0.0`):** Canlı `/dev/i2c-0` donanım veri yolu tarayıcı (`.so` eklenti).
- **RemoteDesk (`v1.2.0`):** Wi-Fi üzerinden canlı web uzak masaüstü, fare ve klavye kontrolü (`service` + `.so`).

### Lisans & Üçüncü Parti Bildirimleri
- SDK ve özgün eklenti kodları **MIT Lisansı** ([LICENSE](LICENSE)) altındadır.
- Oyun motorları ve telifsiz örnek ROM bilgileri için [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) dosyasına bakın.

---

## 🇬🇧 English
**HanOS-Apps** is the serverless GitHub catalog powering **HanStore** on **HanOS** (`ESP32-S31-Korvo-1`, Linux 7.3.9 riscv32 + LVGL 9.6.1).

### Store Catalog (HanOS SDK ABI v1)
- **DOOM (`v1.2.0`):** ESP32-S31 PPA SRM hardware-scaled **800×480 fullscreen** DOOM Shareware (Episode 1) with Keyboard, Mouse & Xbox gamepad controls.
- **NES (`v1.1.0`):** 60 FPS **800×476 fullscreen** NES emulator with 16 kHz ES8389 audio, 2-player support & copyright-free homebrew ROM picker (`/root/Games/NES`).
- **Minesweeper (`v1.0.1`):** Classic 9×9 Minesweeper (`.so` plugin).
- **Tetris (`v1.0.0`):** Ghost piece, high score, Touch, Keyboard & Gamepad support (`.so` plugin).
- **LED Control (`v1.2.1`):** 24-color WS2812 RGB palette, R/G/B mixer, Rainbow & kernel triggers (`.so` plugin).
- **I2C Scan (`v1.0.0`):** Live `/dev/i2c-0` hardware bus scanner (`.so` plugin).
- **RemoteDesk (`v1.2.0`):** Live Wi-Fi web remote desktop & mouse/keyboard control (`service` + `.so`).

### License & Third-Party Notices
- HanOS SDK & original plugin code are licensed under the **MIT License** ([LICENSE](LICENSE)).
- See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for bundled open-source engines and copyright-free homebrew ROMs.

### Building Packages Locally (Zig)
```powershell
powershell -ExecutionPolicy Bypass -File .\build_apps.ps1
```
