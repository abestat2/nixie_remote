# qr_viewer

Firmware for an **M5Stack Atom S3** that acts as the companion for the Nixie clock (repository `NixieClock`, next to this one). It talks to the clock over ESP-NOW and gives you:

- the clock's **Wi-Fi provisioning QR code** on the Atom's screen
- a **status** screen (local time, Wi-Fi channel and signal, uptime, free heap)
- **remote control**: 12/24 hour format, time zone, re-provision
- a scrolling **console** showing the clock's log

The Atom's single button does everything: **short press** = next / toggle, **long press** (0.6 s) = select / open the menu.

## Using it

1. Power on the Atom, then the clock. The Atom says `Looking for a clock...`.
2. When it shows `Found a clock: PROV_XXXXXX`, check the name matches the clock and press the button to pair. The clock only accepts pairing while it is provisioning or for 60 s after power-up.
3. While the clock waits for the phone app, the Atom shows the QR code. Scan it with the **ESP BLE Provisioning** app. Short press switches to the same data as text (device name, PoP) in case the QR code is hard to scan.
4. Once the clock is online the Atom switches to the status screen. Long press opens the menu.

If the clock can't be found (it moved to another Wi-Fi channel, or is off) the Atom hops channels until it answers. On the "Paired / searching" screen a long press offers to forget the clock.

## Build

Needs ESP-IDF v6.1 (the version the clock uses).

```
idf.py set-target esp32s3
idf.py build
idf.py -p <PORT> flash monitor
```

The display, button and LVGL setup come from the `espressif/m5_atom_s3` board support package, so pins and panel offsets aren't in this repository.

## Layout

```
main/
  main.c           NVS init, starts link and UI
  link.c / link.h  ESP-NOW client: pairing, channel hunting, status, commands, console
  ui.c / ui.h      LVGL screens and the one-button navigation
  nixie_proto.h    Wire protocol. Must stay byte-identical to NixieClock/main/nixie_proto.h
sdkconfig.defaults 8 MB flash, LVGL QR widget and fonts
```

## Security notes

Pairing hands the clock's per-pair key to the Atom in one unencrypted frame, after you confirm on the Atom. Pair with no hostile radio in range. After that, traffic is ESP-NOW encrypted. The QR code (and its PoP) is only ever sent over that encrypted link.
