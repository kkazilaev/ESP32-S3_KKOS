[English](README.md) | [Русский](README.ru.md)

# ESP32-S3_KKOS

This firmware works only on ESP32-S3. It does not run on ESP32, ESP32-C3, ESP32-C6 or ESP8266.

Current version: v1.10 (USB).

Author: kkazilaev. Co-authors: DeepSeek (code) and partly Gemini (architecture and prompts).

## Features

- Sub-Ghz with CC1101: receive, transmit, frequency selection and saved slots.
- WiFi: access point scanner, channel analyzer, RSSI radar, hidden SSID finder, packet monitor, deauth tools and client tools. Scanners support Classic and Auto Fast (5 Hz) modes. Deauth Attack supports multi-select checkboxes.
- Bluetooth LE: scanner, tracker radar, vendor monitor, GATT explorer, beacon reader, BLE Spam with 300 ms rotation and test tools.
- LED Control: built-in RGB LED on GPIO 48.
- Browser: text pages with T9 input and an on-screen keyboard. Loading can be cancelled with `*` or `D`.
- USB Modem: the board works as a USB network adapter (RNDIS or NCM) with DPI OFF / Split / SNI modes, Random and Manual MAC selection, and Wi-Fi uplink sharing.
- Settings on `D`: Powerbank Keep-Alive, Flash Mode, Reboot and About.
- Cyrillic to Latin transliteration for Russian WiFi and Bluetooth names.

## Wiring

CC1101 must be powered from 3.3 V only.

| Module | Signal | ESP32-S3 |
|---|---|---|
| CC1101 | SCK | GPIO 12 |
| CC1101 | MISO | GPIO 13 |
| CC1101 | MOSI | GPIO 11 |
| CC1101 | CSN | GPIO 10 |
| CC1101 | GDO0 | GPIO 4 |
| CC1101 | VCC | 3.3V |
| CC1101 | GND | GND |
| OLED SSD1306 128x64, I2C 0x3C | SDA | GPIO 8 |
| OLED SSD1306 128x64, I2C 0x3C | SCL | GPIO 9 |
| OLED SSD1306 128x64, I2C 0x3C | VDD | 3.3V |
| OLED SSD1306 128x64, I2C 0x3C | GND | GND |
| Keypad 4x4 | R1..R4 | GPIO 15, 16, 17, 18 |
| Keypad 4x4 | C1..C4 | GPIO 1, 2, 38, 39 |
| RGB LED | Data | GPIO 48 |

## Keypad 4x4

The order below matches the `rowPins`, `colPins` and `keys` arrays in `ESP32_KKOS.ino`.

```text
     C1   C2   C3   C4
R1 [ 1 ] [ 2 ] [ 3 ] [ A ]
R2 [ 4 ] [ 5 ] [ 6 ] [ B ]
R3 [ 7 ] [ 8 ] [ 9 ] [ C ]
R4 [ * ] [ 0 ] [ # ] [ D ]

Pins on board (left to right): R4 R3 R2 R1 C1 C2 C3 C4
GPIO on ESP32-S3:              18 17 16 15  1  2 38 39
```

| Key | Row + column | GPIO |
|---|---|---|
| 1 | R1 + C1 | GPIO 15 + GPIO 1 |
| 2 | R1 + C2 | GPIO 15 + GPIO 2 |
| 3 | R1 + C3 | GPIO 15 + GPIO 38 |
| A | R1 + C4 | GPIO 15 + GPIO 39 |
| 4 | R2 + C1 | GPIO 16 + GPIO 1 |
| 5 | R2 + C2 | GPIO 16 + GPIO 2 |
| 6 | R2 + C3 | GPIO 16 + GPIO 38 |
| B | R2 + C4 | GPIO 16 + GPIO 39 |
| 7 | R3 + C1 | GPIO 17 + GPIO 1 |
| 8 | R3 + C2 | GPIO 17 + GPIO 2 |
| 9 | R3 + C3 | GPIO 17 + GPIO 38 |
| C | R3 + C4 | GPIO 17 + GPIO 39 |
| * | R4 + C1 | GPIO 18 + GPIO 1 |
| 0 | R4 + C2 | GPIO 18 + GPIO 2 |
| # | R4 + C3 | GPIO 18 + GPIO 38 |
| D | R4 + C4 | GPIO 18 + GPIO 39 |

## Buttons

| Key | Action |
|---|---|
| A | Move up in a list. |
| B | Move down in a list. |
| # | Confirm or start. |
| C | Toggle. |
| * | Back or exit. |
| D | Open settings from any screen. |
| 1..9 | Go to items 1..9. Press the same digit again to start the item. In Sub-Ghz, the digits send saved slots. |
| 0 | Works like the other digits, but as item 10, not 0. |

## Flashing

Files and addresses for Espressif Flash Download Tool:

| File | Address |
|---|---|
| `0x0000_bootloader.bin` | `0x0000` |
| `0x8000_partitions.bin` | `0x8000` |
| `0xe000_boot_app0.bin` | `0xe000` |
| `0x10000_ESP32_KKOS.bin` | `0x10000` |

Web installer: https://kkazilaev.github.io/ESP32-S3_KKOS/

To build from source, install arduino-cli and the ESP32 core, then run `.\flash.ps1` or `.\flash.ps1 -Upload`.

Use the firmware only on your own devices and test setups. License: MIT. See `LICENSE` and `DISCLAIMER.md`.

The firmware has a few hidden extras. They are undocumented on purpose.
