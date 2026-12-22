# Cyberdeck Basic OS (v0.1)

A lightweight, touch-driven terminal and network diagnostic firmware for the **ESP32 Cheap Yellow Display (CYD)** built with **ESP-IDF** and **LVGL** (`esp_lvgl_port`).

## Features

- **Retro Terminal UI (`ui.c` / `ui.h`):** Scrollable terminal history, command input field, and on-screen LVGL virtual keyboard (`LV_KEYBOARD_MODE_TEXT_UPPER` / `TEXT_LOWER`).
- **Wi-Fi Management:** Interactive AP scan sorted by RSSI (top 5 networks), guided credential prompt, and STA connection with retry handling via FreeRTOS event groups.
- **Network Diagnostics:**
  - `IP` and `NETINFO` (IP, subnet mask, gateway)
  - `PING <HOST/IP>` (DNS resolution + 4-packet ICMP ping via `ping/ping_sock.h`)
  - `NETSCAN` (subnet ARP sweep in 16-host batches reporting active IP last octets and MAC addresses)
  - `CLOCK` (SNTP sync against `pool.ntp.br` / `pool.ntp.org` with `BRT3` timezone and live clock refresh)
- **Hardware Controls:** `DWRITE <R|G|B> <0|1>` for the active-low RGB LED on the CYD, plus `REBOOT` and `CLEAR`.
- **Thread-Safe LVGL Updates:** Background FreeRTOS tasks synchronize UI updates through `lvgl_port_lock()` / `lvgl_port_unlock()`.

## Hardware & Pinout (ESP32 CYD)

| Subsystem | Bus / Peripheral | Signals / GPIO Pins | Notes |
| :--- | :--- | :--- | :--- |
| **Display (ILI9341)** | SPI2 (`HSPI`), 40 MHz | MOSI `13`, MISO `12`, CLK `14`, CS `15`, DC `2`, RST `-1`, Backlight `21` | DMA-enabled (`SPI_DMA_CH_AUTO`), `MADCTL` `0x28` |
| **Touch (XPT2046)** | SPI3 (`VSPI`), 2.5 MHz | MOSI `32`, MISO `39`, CLK `25`, CS `33`, IRQ `36` (polling mode in firmware) | `240x320` native mapping with `mirror_y = true` |
| **RGB LED** | GPIO | R `4`, G `16`, B `17` | Active-low (`0` = ON, `1` = OFF) |

## Project Structure

```text
.
├── main/
│   ├── main.c        # Hardware init (SPI2/SPI3, ILI9341, XPT2046, esp_lvgl_port) & clock task
│   ├── ui.h          # UI initialization and uptime/clock hook declarations
│   └── ui.c          # Terminal UI, command parser, Wi-Fi, PING, NETSCAN, SNTP, RGB LED
└── README.md
```

## Build & Flash (ESP-IDF)

1. Configure your target and dependencies in ESP-IDF (ensure esp_lcd_ili9341, esp_lcd_touch_xpt2046, and esp_lvgl_port are available in your component manager / idf_component.yml).

2. Set the target and build:

```bash
idf.py set-target esp32
idf.py build
```

3. Flash and monitor serial logs:

```bash
idf.py -p <PORT> flash monitor
```

## Terminal Commands

| Command | Description |
| :--- | :--- |
| `INFO` | Lists available commands |
| `WIFI` | Scans Wi-Fi networks and shows the top 5 by RSSI (`1`-`5` selects network, then prompts for password) |
| `IP` | Prints the current STA IPv4 address |
| `NETINFO` | Prints IP, netmask, and gateway |
| `PING <HOST/IP>` | Resolves hostname/IPv4 and sends 4 ICMP echo requests |
| `NETSCAN` | Scans `.1`–`.254` via ARP and lists responding hosts + MACs |
| `CLOCK` | Syncs time via SNTP (`BRT3`) and enables live terminal clock updates |
| `DWRITE <R\|G\|B> <0\|1>` | Controls the RGB LED (`1` = ON, `0` = OFF) |
| `REBOOT` | Restarts the ESP32 |
| `CLEAR` | Clears terminal output |

## Known Limitations & Engineering Notes (v0.1)
* NVS / Wi-Fi lifecycle: wifi_init_once() initializes NVS, esp_netif, default event loop, and Wi-Fi lazily on first Wi-Fi use; wifi_scan_task() calls esp_wifi_disconnect() before scanning.
* Concurrency & shared state: term_state, top_aps, and clock_active are accessed across UI callbacks and worker tasks without explicit mutexes; lv_textarea_set_text(ta_output, ...) in ui_update_uptime() assumes the caller already holds lvgl_port_lock().
* Error handling: Several esp_wifi_* and esp_ping_* calls ignore return codes in background tasks; wifi_connect_task() uses portMAX_DELAY on xEventGroupWaitBits().
* Security: Wi-Fi passwords are entered via the on-screen keyboard in plain text during the session and are not persisted to NVS.
