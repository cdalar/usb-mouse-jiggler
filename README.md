# USB Mouse Jiggler

Tiny firmware that turns a **Seeed XIAO ESP32-S3** into a plain USB mouse named
"USB Mouse". Every 30-40 seconds it nudges the pointer 2 px and straight back,
so the computer never goes idle (screen lock, "away" status, sleep timers).
Plug it in and it works: no pairing, no driver, no serial port.

## Hardware

Any board with native USB-OTG works, so ESP32-S2 and ESP32-S3. The ESP32-C3 and
C6 will **not** work: their USB port is a fixed serial/JTAG peripheral and
cannot enumerate as a HID device. The build targets the
[Seeed XIAO ESP32-S3](https://www.seeedstudio.com/XIAO-ESP32S3-p-5627.html);
other S3 boards need a different `FQBN` in `build.env` (and a matching flash
size in the image header).

Neither the flash size nor PSRAM matters here. The firmware is ~330 KB and uses
about 54 KB of RAM.

## Get the firmware

Download `usb-mouse-xiao-esp32s3-<version>-full.bin` from the
[latest release](../../releases/latest), or build it yourself (below).

## Flash

The image is complete (bootloader, partition table, app) and is written at
**`0x0`**.

```sh
pip install esptool
esptool --chip esp32s3 --port /dev/ttyACM0 write-flash 0x0 usb-mouse-xiao-esp32s3-<version>-full.bin
```

Or use [ESP Launchpad](https://espressif.github.io/esp-launchpad/) in Chrome or
Edge: DIY tab, connect, pick the file, address `0x0`, Program.

**The firmware has no serial port, so put the board in download mode first:**
hold **BOOT** while plugging in the USB cable (or hold BOOT and tap RESET).
Do this for the first flash and every re-flash.

Verify a download against `SHA256SUMS` from the release:
`sha256sum -c SHA256SUMS --ignore-missing`.

## Build from source

Needs [arduino-cli](https://arduino.github.io/arduino-cli/) (and `make`).

```sh
make setup      # installs the pinned ESP32 core
make            # compiles, writes dist/usb-mouse-xiao-esp32s3-<version>-full.bin
make flash PORT=/dev/ttyACM0
```

The toolchain and board settings live in one file, `build.env`, which the
Makefile and CI both read. Two settings are load-bearing:

- `USBMode=default` is **USB-OTG (TinyUSB)**. Hardware CDC and JTAG cannot be a mouse.
- `CDCOnBoot=cdc` means **Disabled** (the labels are swapped in the XIAO board
  definition). It keeps the board a mouse only, with no serial interface.

Never flash `build-out/*.merged.bin` directly. The core pads it to the whole
flash chip; `scripts/make-full-image.sh` cuts it right after the app and
refuses if anything non-empty would be lost.

## Tuning

Constants at the top of `usb_mouse_jiggler/usb_mouse_jiggler.ino`:

| Constant | Default | Meaning |
|---|---|---|
| `JIGGLE_EVERY_MS` | 30000 | base gap between nudges |
| `JIGGLE_RANDOM_MS` | 10000 | extra random 0..N ms, so it isn't metronomic |
| `JIGGLE_PIXELS` | 2 | size of the nudge (it moves back afterwards) |
| `SETTLE_MS` | 40 | pause between the out and back moves |

## AI keyboard and mouse (`usb_ai_hid`, in progress)

A second firmware for the same board turns it into a USB **keyboard plus
absolute mouse** that takes commands over Wi-Fi, so an AI model can type and
click on the computer it is plugged into. The design and milestones are in
[`docs/plans/ai-keyboard.md`](docs/plans/ai-keyboard.md). This is milestone 1:
the firmware and its HTTP API. The MCP server and screen capture come next.

The target must use the **US keyboard layout**, and the board only joins
**2.4 GHz** Wi-Fi.

### Build and flash

```sh
make setup                               # once: ESP32 core + ArduinoJson
scripts/make-secrets.sh                  # Wi-Fi SSID/password + a random API token
make DEVICE=ai-hid                       # dist/usb-ai-hid-xiao-esp32s3-<version>-full.bin
make flash DEVICE=ai-hid PORT=/dev/cu.usbmodem1101   # hold BOOT while plugging in
```

`scripts/make-secrets.sh` writes `usb_ai_hid/secrets.h` (gitignored) and prints
the token. Run it in your own terminal, because it prompts for the Wi-Fi
password. The credentials are compiled into that build, so keep the image
private. (A later milestone replaces this with on-device setup.)

Plug the board into the target. The orange LED stays on until it joins Wi-Fi.
It is then reachable as `http://ai-hid.local`.

### API

Every request needs `Authorization: Bearer <token>`. `scripts/ai-hid.sh` adds
it from `secrets.h`:

```sh
scripts/ai-hid.sh status
scripts/ai-hid.sh keys  '{"keys":["ctrl","alt","t"]}'
scripts/ai-hid.sh type  '{"text":"echo hello from the ESP32\n"}'
scripts/ai-hid.sh mouse/click '{"x":0.5,"y":0.5}'
scripts/ai-hid.sh release
```

| Endpoint | Body | Effect |
|---|---|---|
| `GET /status` | none | version, USB mounted, IP, Wi-Fi signal |
| `POST /type` | `{"text":"...","delay_ms":10}` | types US-ASCII text (`\n` = Enter), up to 2000 chars |
| `POST /keys` | `{"keys":["cmd","space"]}` | presses a combo, then releases it |
| `POST /mouse/move` | `{"x":0.5,"y":0.5}` | absolute pointer position, 0–1 of the screen |
| `POST /mouse/click` | `{"x":0.5,"y":0.5,"button":"left","count":1}` | optional move, then click (`count` 2 = double) |
| `POST /mouse/drag` | `{"from":[x,y],"to":[x,y],"duration_ms":300}` | press, move, release |
| `POST /mouse/scroll` | `{"dy":3,"dx":0}` | notches; `dy` > 0 scrolls down |
| `POST /sequence` | `{"steps":[{"keys":[...]},{"sleep_ms":800},{"text":"..."}]}` | runs steps in order; `"hold":["cmd"]` on a step keeps keys down around it |
| `POST /release` | none | releases every key and button |

Key names: `ctrl`, `shift`, `alt`/`option`, `cmd`/`win`/`gui` (with `r` prefix
for the right-hand ones), `enter`, `tab`, `esc`, `backspace`, `delete`,
`space`, arrows, `home`, `end`, `pageup`, `pagedown`, `f1`–`f24`, or a single
character. A request with an unknown key or non-ASCII text is rejected, and
nothing is typed.

Opening a terminal on the target:

| Target | Sequence |
|---|---|
| macOS | `{"steps":[{"keys":["cmd","space"]},{"sleep_ms":600},{"text":"Terminal\n"},{"sleep_ms":1500}]}` |
| Ubuntu (GNOME) | `{"steps":[{"keys":["ctrl","alt","t"]},{"sleep_ms":1500}]}` |
| Windows | `{"steps":[{"keys":["win","r"]},{"sleep_ms":600},{"text":"cmd\n"},{"sleep_ms":1500}]}` |

**Security:** anyone on your network with the token can type and click on the
target. Plug it only into machines you own or may control, and keep it on a
trusted network (the API is plain HTTP).

## Enclosure

`hardware/xiao-esp32s3-enclosure.stl` is a two-part case: a 20.6 × 23.8 ×
7.3 mm box with a USB-C opening, and a press-fit lid with vent slots and pin
holes over BOOT and RESET. Print both flat, without supports. It fits the plain
XIAO ESP32-S3, not the Sense (the camera board is too tall).

The STL is generated by `hardware/enclosure.py`. Change the dimensions at the
top of the script, then rebuild it with `uv run hardware/enclosure.py`.

## CI and releases

- `ci.yml` compiles on every PR and push to `main` and uploads the flashable
  image as an artifact (14 days), so a PR can be tested on a board.
- `release.yml` runs when a `v*` tag is pushed:
  ```sh
  git tag v1.0.0 && git push origin v1.0.0
  ```
  It publishes the full image, the app-only image and `SHA256SUMS`. A tag with a
  suffix (`v1.0.0-rc.1`) becomes a prerelease.
- Dependabot keeps the GitHub Actions current. The core and arduino-cli pins in
  `build.env` are bumped by hand.

## License

MIT, see [LICENSE](LICENSE).
