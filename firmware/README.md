# Tab5 Serial Monitor firmware images

Built with ESP-IDF 5.5.2 for **ESP32-P4 / M5Stack Tab5**, 16 MB flash.

## Files

| File | Offset | Purpose |
| --- | --- | --- |
| `tab5_serial_monitor_full.bin` | `0x0` | Bootloader + partition table + application, easiest to flash |
| `tab5_serial_monitor.bin` | `0x10000` | Application image only (for OTA/custom workflows) |

## Flash the merged image (preserves NVS)

From an ESP-IDF terminal (replace `COM5`):

```powershell
python -m esptool --chip esp32p4 -p COM5 -b 460800 ^
  --before default_reset --after hard_reset ^
  write_flash 0x0 tab5_serial_monitor_full.bin
```

Or use the helper (it backs up NVS at `0x9000/0x6000`, flashes the full image,
then restores NVS so Wi-Fi credentials survive):

```powershell
.\flash.ps1 -Port COM5
```

Use the helper with `-FactoryReset` only when you deliberately want to erase
saved Wi-Fi credentials:

```powershell
.\flash.ps1 -Port COM5 -FactoryReset
```

The merged image starts with padding up to the ESP32-P4 bootloader offset (`0x2000`), so flash it at **0x0**, not at 0x10000.

## Verify

SHA-256:

```text
24B175A71DC8CCBD9B8FF62368ACD8A17D4A07C88F0C5A6BE688FA90B4C5E97B  tab5_serial_monitor_full.bin
DD0349940BFF6D96BBC33B01EE4D813183D76A9DD05315F6FFEE557B5A0D17D5  tab5_serial_monitor.bin
```

## Notes

- The image was flashed and boot-tested on the physical Tab5 over COM7; ESP-Hosted identifies the ESP32-C6 and the Wi-Fi switch boots off.
- The application UART is UART1 on GPIO53 (RX) / GPIO54 (TX), 3.3 V TTL. The ESP-IDF console remains on UART0.
- Settings are in `../sdkconfig.defaults`; UI/board sources are in `../main`.
- A raw `esptool write_flash 0x0 tab5_serial_monitor_full.bin` writes padding across the NVS partition and will erase saved Wi-Fi credentials. The `flash.ps1` helper backs up and restores NVS around that write; alternatively flash `tab5_serial_monitor.bin` only at `0x10000` for updates.
- Wi-Fi credentials are stored in the NVS namespace `wifi_cfg` (`ssid`, `pass`); the Wi-Fi enable switch is intentionally not persisted and boots off.
