# ESP32 World Time Clock

An ESP32-WROOM clock that shows UTC date, London time and US Eastern /
Mountain / Pacific times on a 20×4 I²C LCD. Time comes from NTP, and
daylight-saving changes are handled automatically through POSIX TZ rules.

```
┌────────────────────┐
│  Sun 07 Jun 2026   │  UTC date
│London: 21:10:02 BST│  London HH:MM:SS + GMT/BST
│ 08:34  05:34  04:34│  Eastern / Mountain / Pacific
│  EDT    MDT    PDT │  zone abbreviations (standard or daylight)
└────────────────────┘
```

Because it is meant to run where no serial cable is attached, everything
after the first flash happens over WiFi: firmware updates (OTA), crash and
reboot diagnostics, and changing the WiFi network.

## Hardware

| Part | Notes |
|---|---|
| ESP32-WROOM dev board (`esp32dev`) | |
| 20×4 HD44780 LCD with I²C backpack | SDA → GPIO 21, SCL → GPIO 22, 5 V, GND |

The LCD's I²C address is detected at boot (0x27 and 0x3F are tried first,
then the whole bus).

## Building and flashing

Requires [PlatformIO](https://platformio.org/) (CLI or the VS Code extension).

### 1. Set the OTA password (once)

The password protecting network uploads and the WiFi-reset endpoint is
compiled in from an environment variable, so it never goes into the repo.
Add it to `~/.bashrc` (or your shell's equivalent):

```sh
export WORLDCLOCK_OTA_PASSWORD='choose-something'
```

If it isn't set, the build stops with
`Set WORLDCLOCK_OTA_PASSWORD in your environment before building`.

### 2. First flash: USB

```sh
pio run -e esp32dev -t upload
```

(The board usually appears as `/dev/ttyACM0` or `/dev/ttyUSB0`; add
`--upload-port <port>` if PlatformIO picks the wrong one.)

### 3. Every update after that: WiFi

```sh
pio run -e ota -t upload
```

This uploads to `worldclock.local`. If the name doesn't resolve (mDNS is
not always reliable), use the clock's IP address, which is shown on the LCD
at boot and on the diagnostics page:

```sh
pio run -e ota -t upload --upload-port 192.168.x.y
```

To confirm the right device before uploading:
`avahi-browse -rt _arduino._tcp` should list `worldclock`.

## First-time WiFi setup

On first boot (no saved network), the clock opens a setup access point:

1. The LCD shows **WiFi Setup Mode**.
2. On a phone or laptop, join the WiFi network **`WorldClock-AP`**.
3. A setup page should open automatically; if not, browse to
   **http://192.168.4.1**.
4. Choose your network and enter its password. The clock saves it,
   connects, and starts showing the time.

The portal stays open for 3 minutes. If nothing is configured in that time,
the clock reboots and opens the portal again.

## Changing the WiFi network later

There are two ways:

- **The old network is gone** (you moved house, or changed the router's SSID
  or password): nothing to do. At boot the clock can't reach the saved
  network, so it opens the `WorldClock-AP` portal by itself. Follow the
  first-time steps above.

- **The old network still works but you want to switch:** erase the saved
  network over HTTP, using the OTA password:

  ```sh
  curl -X POST -d password="$WORLDCLOCK_OTA_PASSWORD" http://worldclock.local/wifi/reset
  ```

  The clock replies, erases its saved WiFi, reboots, and opens the
  `WorldClock-AP` portal. A wrong or missing password returns
  `403 Forbidden`, and the attempt is recorded in the event log.

> Note: if the clock loses WiFi, it keeps showing the time from its internal
> clock and puts a `!` in the bottom-right corner of the display. It retries
> the connection every minute. If WiFi is still gone after 6 hours, it reboots
> deliberately so that the portal can open if the network has really gone.
> Before the first NTP time sync after boot, it waits only 2 minutes, because
> there is no time to show yet. These reboots show up in the boot history as
> `cause=wifi-lost-timeout`. They are not crashes.

## Diagnostics

Open **http://worldclock.local/** (or `http://<clock IP>/`) in a browser or
with `curl`. The plain-text page shows:

- **Current state:** time, uptime, boot number, heap (free / lowest ever /
  largest free block), WiFi network and signal strength (RSSI), build time.
- **Boot history:** the last 20 boots, stored in flash so they survive power
  loss. Each entry has:
  - the **reset reason**: `POWERON`, `SW` (deliberate restart),
    `PANIC` (crash), `TASK_WDT` / `INT_WDT` (watchdog), `BROWNOUT` (supply
    voltage dip), and so on.
  - the **cause** of a deliberate restart: `ota-update`,
    `wifi-lost-timeout`, `wifi-portal-timeout` or `wifi-reset`.
  - a **snapshot from just before the reset**: approximate time, uptime and
    heap.
  - for crashes, the **crashing task, program counter and backtrace** from
    the core dump.
- **Event log:** the last 40 events (WiFi lost/reconnected, NTP sync, OTA
  updates, a heap reading every 15 minutes). This is kept in RAM that
  survives crashes and soft resets, but not power-off.

### Endpoints

| Method | Path | Purpose |
|---|---|---|
| GET | `/` | Diagnostics page |
| GET | `/coredump` | Download the last crash's core dump |
| POST | `/clear` | Wipe boot history, event log and core dump |
| POST | `/wifi/reset` | Erase saved WiFi and reboot into the setup portal (needs `password=`) |

### Decoding a crash

Backtrace addresses from the page can be turned into function names and line
numbers. This needs the **same `firmware.elf` that is running on the
clock**, so don't rebuild before decoding:

```sh
~/.platformio/packages/toolchain-xtensa-esp32/bin/xtensa-esp32-elf-addr2line \
    -pfiaC -e .pio/build/esp32dev/firmware.elf 0x400d1234 0x400d5678 ...
```

(Use `.pio/build/ota/firmware.elf` if the running firmware was uploaded with
the `ota` environment.)

For full detail (every task's stack and variables), download the core dump
and inspect it with Espressif's `esp-coredump` tool (`pip install esp-coredump`):

```sh
curl -o coredump.bin http://worldclock.local/coredump
esp-coredump info_corefile --core-format raw -c coredump.bin .pio/build/esp32dev/firmware.elf
```

### What healthy looks like

Over hours, the 15-minute heap readings in the event log should stay roughly
level (about 220 KB free), and the boot history should contain no `PANIC`
or watchdog resets.

## Project layout

| File | Contents |
|---|---|
| `src/main.cpp` | LCD, WiFiManager setup, NTP, time-zone handling, display |
| `src/diag.cpp`, `src/diag.h` | Boot history, event log, HTTP diagnostics, OTA, WiFi reset |
| `platformio.ini` | `esp32dev` (USB) and `ota` (WiFi) build environments |

## History

Early versions rebooted every few minutes. The cause was a heap leak in
newlib's `setenv()`: switching the `TZ` variable between strings of
different lengths five times a second leaked a little memory each time,
until allocations failed. The clock now writes `TZ` into a single buffer
allocated once (see `setTZ()` in `src/main.cpp`).

## License

See [LICENSE](LICENSE).
