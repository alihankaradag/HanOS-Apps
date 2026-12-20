# HanOS-Apps — Official App Store Catalog for HanOS (ESP32-S31 Linux)

Official zero-server GitHub App Store repository powering **HanStore** on **HanOS** (`ESP32-S31-Korvo-1`, Linux 7.3.9 riscv32 + LVGL 9.6.1).

## Apps Included (ABI v1)
- **HanDesk (`service` + `.so`)** — AnyDesk-style live web remote desktop (`http://<board-ip>:8080`) with RLE RGB565 live screen streaming, 4-digit PIN security, and real-time remote mouse & keyboard control.
- **I2C Scan (`plugin` `.so`)** — Live `/dev/i2c-0` hardware bus scanner identifying Korvo-1 peripherals (`ES8389`, `GT1158`, `SC101IOT`, etc.).
- **HanCalc (`plugin` `.so`)** — Native Obsidian & Crimson calculator plugin sharing HanOS's LVGL runtime (~10 KB!).

## Building Packages Locally (Windows + Zig)
```powershell
powershell -ExecutionPolicy Bypass -File .\build_apps.ps1
```
