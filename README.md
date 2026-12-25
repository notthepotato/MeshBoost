# MeshBoost

MeshBoost is a fork of the [Meshtastic firmware](https://github.com/meshtastic/firmware) tuned for the **LILYGO T-Beam**. It stays fully compatible with stock Meshtastic: same radio protocol, same encryption, and the official Android, iOS and web apps all work. It talks to regular Meshtastic nodes on the same mesh.

Based on Meshtastic's **2.8** development line (2.8.3 plus the upstream fixes since, heading for 2.8.4), which upstream ships as alphas; their stable channel is still 2.7.x. All other boards still build, but the T-Beam is the one this fork targets.

## What it adds

### Fewer lost messages

- **DM outbox.** In stock firmware, a direct message to a node that is off or out of range gives up after its retries and shows as failed. MeshBoost keeps it in a small outbox (up to 8 messages, 24 hours). The next time that node is heard on the mesh, the message goes out again automatically, up to 6 rounds. If it then gets through, your app gets the delivery ACK against the original message, so it flips from failed to delivered, and the T-Beam's screen says so too.
  - **Relayed but never confirmed.** Stock firmware stops retrying as soon as it hears any relay repeat your message, even if it never reaches the other person. MeshBoost waits 3 minutes for the destination's own ACK, and otherwise sends it again when that node is heard (at most twice more).
  - **Spaced rounds.** The wait after each failed round grows from 1 minute to an hour, so a weak link can't use up every round in minutes. If the node sends something to you, the wait drops back to 1 minute.
  - **In order.** Several messages to one node go out oldest first, one at a time. As soon as the node confirms one, the rest follow within seconds instead of waiting their turn.
  - **Missing key.** If the other node answers that it doesn't have your encryption key, the message is sent again after your node's info (with the key) has gone out.
- **Hop stretch.** A DM sent with a hop limit of 3 can never reach a node that is 5 hops away. When the destination's hop count is known and recent (heard in the last 3 hours), MeshBoost raises that one DM's hop limit to exactly what it needs (max 7). Stock firmware already does the same for replies. Only text DMs are affected, not broadcasts.

### Longer battery life

- **Battery saver.** When running on battery with no charger connected, periodic broadcasts (position, telemetry) and GPS wake-ups are stretched **2×** below 30 % and **4×** below 15 %. It switches off as soon as the charger is plugged in or the battery climbs back 5 % above the threshold. Your saved settings are never changed; the scaling happens at runtime.
- **Unplugged computers are noticed.** Stock firmware treats a computer on USB as connected for 15 minutes after its last word, which keeps the screen on and sends its messages nowhere. On the T-Beam Supreme, MeshBoost closes the connection 30 seconds after the cable is pulled, and keeps the last 10 messages for when it is plugged back in.
- **Runtime estimate.** Learns how fast your battery percentage drops and shows roughly how much time is left. No battery-capacity setting needed.

### Recovers from a crash loop

If the node crashes 5 times in a row within a minute of starting, it starts once more without its saved settings. They are kept in `/prefs.crashed`, and the node behaves like a new one: set the region again. If it still crashes 5 times, the settings weren't the cause and are put back. If it crashes while opening its storage, the storage is formatted. Unplugging it (with the battery out) starts the count over, and a factory reset also deletes the kept settings.

### Better screen and menus (OLED / BaseUI)

- **Link screen.** Shows the last packet's RSSI and SNR, a live link-margin bar, the average and worst margin over the last 16 packets, and your strongest direct neighbors.
- **Battery screen.** Shows battery %, voltage and charge state, the time-left estimate, the battery-saver level, the outbox count, and which apps are connected (for example `Apps: BT+USB`).
- **MeshBoost menu** under *System*: turn the battery saver, DM outbox and hop stretch on or off, and clear the outbox. Settings survive reboots (`/prefs/meshboost`).
- Both screens can be hidden from *Display Options → Show/Hide Frames*.

### Range and signal tuning

- **True link margin.** Stock signal bars use a fixed guess per preset. MeshBoost measures SNR against the real decode floor of your spreading factor (for example −17.5 dB on LongFast/SF11). The margin is how many dB of fade a link can take before packets stop decoding, which makes it a reliable number for aiming antennas, picking a mounting spot or judging a preset change. The grades are Edge < 0 dB, Weak < 4, Fair < 8, Good < 14, otherwise Strong.

### Phone app and computer at the same time

Stock firmware has one queue of packets for all connected apps, so with the phone app on Bluetooth and a computer on USB, each message reaches whichever app reads first and both miss some. MeshBoost gives every connected app its own copy of each packet and send status, so the Meshtastic app and the cyberdeck can stay connected together. Each app can fall up to 8 packets behind before the oldest copy is dropped. If one of them goes away for a while (a phone out of Bluetooth range while the cyberdeck stays on USB), the last 10 messages and delivery receipts it missed wait for it. MeshBoost's own status replies (port 300) go only to the app that asked for them, so they don't wake the phone. Stock firmware also never shows one app what another app sent, so text messages typed in the phone app are copied to apps that use MeshBoost's status channel (the cyberdeck), which shows them as yours with their delivery receipts.

### Cyberdeck / computer control

Plug the T-Beam into a computer by USB (or reach it over Wi-Fi) and MeshBoost's status and switches are available to the connected app. The [Mini-Cyberdeck](https://github.com/notthepotato/Mini-Cyberdeck) **MESH** page uses this: it shows chat, the node list with link margins, battery time left, and toggles the saver, outbox and hop stretch from the deck's keyboard.

The channel is a normal Meshtastic API packet on private portnum **300**, addressed to the node's own number. Only the locally connected client is answered; nothing on this port is ever sent over the air. Send one of these ASCII commands as the payload:

`status` · `saver on` · `saver off` · `outbox on` · `outbox off` · `outbox clear` · `outbox list` (1.3.0+) · `hops on` · `hops off`

Each command gets one reply packet on port 300 (`request_id` = your packet's id) with compact JSON:

```json
{"v":"1.7.1","ok":1,"bat":[1,87,3980,0,0,580],"sv":[1,0,1],"ob":[1,1],"hs":1,
 "lk":[1,-97,-3.5,14.0,9.1,3.0,16,11,12,305441741,0],"cl":[2,1]}
```

| Key | Fields, in order |
| --- | --- |
| `bat` | has battery, %, mV, external power, charging, minutes left (0 = still learning) |
| `sv` | saver enabled, level (0 off, 1 save, 2 deep), interval multiplier |
| `ob` | outbox enabled, messages waiting |
| `hs` | hop stretch enabled |
| `lk` | heard anything, RSSI, SNR, margin dB, average margin, worst margin, samples, spreading factor, seconds since last packet, last sender node number, hops of last packet |
| `cl` | connected apps receiving packets (including the one asking), how many of them are on Bluetooth (1.1.0+) |

`outbox list` replies with the held DMs instead, oldest first: `{"v":"1.3.0","ok":1,"obl":[[305441741,75,2,0]]}`. Each entry is the destination's node number, minutes held, redeliveries so far, and state (0 waiting for the node, 1 on the air, 2 relayed and waiting for confirmation).

From the Meshtastic Python library, send a command with:

```python
import meshtastic.serial_interface
iface = meshtastic.serial_interface.SerialInterface()
iface.sendData(b"saver off", destinationId=iface.myInfo.my_node_num, portNum=300)
```

The reply arrives as an ordinary received packet on port 300.

## Build and flash (Windows, macOS or Linux)

You need [VS Code](https://code.visualstudio.com/) with the [PlatformIO extension](https://platformio.org/install/ide?install=vscode), or the PlatformIO CLI.

| Board | PlatformIO env |
| --- | --- |
| T-Beam v1.x (ESP32, AXP192/AXP2101) | `tbeam` |
| T-Beam Supreme (ESP32-S3) | `tbeam-s3-core` |
| T-Beam v0.7 | `tbeam0_7` |

```sh
git clone --recurse-submodules https://github.com/notthepotato/MeshBoost.git
cd MeshBoost
pio run -e tbeam-s3-core -t erase    # first time only (see below); erases the node's settings
pio run -e tbeam-s3-core -t upload   # build and flash over USB
pio device monitor -b 115200         # watch the log ("MeshBoost 1.7.1: ...")
```

Always name the env for your board (`-e tbeam` for a T-Beam v1.x). The default
env is `tbeam-s3-core`. Another board's build (for example upstream's old default,
`heltec-v3`) still flashes onto a Supreme, but it drives the wrong screen (static)
and talks on the wrong serial pins, so nothing answers on USB.

**Erase the first time.** `-t upload` doesn't erase, so it keeps the old settings
files. MeshBoost is built on Meshtastic 2.8, which changed how settings are
stored, so coming from Meshtastic 2.7 or older (or other firmware) an erase is the
clean start. Later uploads don't need it. After the erase:

1. On the phone, remove the old node in the Bluetooth settings ("Forget this
   device"). The erase deletes the node's half of the pairing, so the phone can't
   connect until you do.
2. Pair again in the Meshtastic app. The PIN is on the node's screen.
3. Set the region (the node can't send until you do), then add your channels again.

In VS Code, pick the env in the PlatformIO sidebar (**tbeam-s3-core > Platform >
Erase Flash**, then **General > Upload**) rather than the generic Upload button in
the status bar.

**Prebuilt images:** every push to `master` runs the *MeshBoost firmware build* workflow. It runs the tests, builds `tbeam` and `tbeam-s3-core`, and replaces the [`firmware-latest` release](https://github.com/notthepotato/MeshBoost/releases/tag/firmware-latest) with:

| Board | Full install, flash at `0x0` | Update, flash at `0x10000` |
| --- | --- | --- |
| T-Beam Supreme | `meshboost-tbeam-s3-core-factory.bin` | `meshboost-tbeam-s3-core-update.bin` |
| T-Beam v1.x | `meshboost-tbeam-factory.bin` | `meshboost-tbeam-update.bin` |

- **Full install:** erases settings. Use it the first time, coming from Meshtastic 2.7 or older, LilyGO's factory firmware, TinyUF2 or SoftRF. Then follow the three steps above.
- **Update:** keeps your settings. Only for a board that already runs MeshBoost or Meshtastic 2.8+; it replaces just the app, so it may not start on a board laid out for other firmware.

Flash them with esptool 5 (`pip install "esptool>=5"`), from the folder you downloaded them to. If `esptool` isn't found, use `python -m esptool`.

T-Beam Supreme:

```sh
# full install
esptool --chip esp32s3 erase-flash
esptool --chip esp32s3 write-flash 0x0 meshboost-tbeam-s3-core-factory.bin
# or update (keeps settings)
esptool --chip esp32s3 write-flash 0x10000 meshboost-tbeam-s3-core-update.bin
```

T-Beam v1.x:

```sh
# full install
esptool --chip esp32 erase-flash
esptool --chip esp32 write-flash 0x0 meshboost-tbeam-factory.bin
# or update (keeps settings)
esptool --chip esp32 write-flash 0x10000 meshboost-tbeam-update.bin
```

If the board doesn't answer esptool, close anything else that uses its port, then
put it in download mode: hold **BOOT**, press and release **RST**, and let go of
**BOOT**. Press **RST** after flashing if the screen stays dark.

On Linux, the Mini-Cyberdeck installer can download and flash these for you
(`bash install-mesh.sh --flash`). It checks the board's partition table first,
picks the update or the full install to match, and then watches the board start. Upstream Meshtastic's CI workflows aren't included; this repo only runs its own build.

### Going back to stock Meshtastic

This erases the node's settings and keys.

1. Erase the board with the `erase-flash` command for it above (or `pio run -e tbeam-s3-core -t erase`).
2. Open [flasher.meshtastic.org](https://flasher.meshtastic.org) in Chrome or Edge, pick **LILYGO T-Beam Supreme** (or your T-Beam) and a release, and do a full install, not an update.
3. Forget the node in the phone's Bluetooth settings, pair again, and set the region.

## Good to know

- Held messages survive a restart (`/prefs/meshboost_outbox`). Their text is stored unencrypted in flash, like the message history the firmware already keeps. Time spent switched off counts toward the 24 hours once the node knows the time.
- If you resend a held DM by hand, the outbox drops its own copy, so the other person doesn't get it twice from that.
- If a message arrives but every ACK for it is lost on the way back, the other person can see it more than once.
- A redelivery uses a new packet ID, because relays drop repeats of an ID they've already seen. The exception is the first redelivery to a node that hears you directly: it repeats the original ID, so a node that already has the message just confirms it again. The ID swap is why the delivery ACK is translated back to the original.
- Log lines start with `MeshBoost:`, so `pio device monitor` shows exactly when a DM is held, redelivered or acknowledged and when the saver changes level.

## Code map

| Path | What |
| --- | --- |
| `src/meshboost/OutboxCore.h` | DM outbox state machine (pure, unit-tested) |
| `src/meshboost/OutboxFile.h` | Held messages in flash: format and checksum (pure, unit-tested) |
| `src/meshboost/ClientLine.h` | Connected-apps line (pure, unit-tested) |
| `src/meshboost/BatterySaverPolicy.h` | Battery saver levels and runtime estimator (pure, unit-tested) |
| `src/meshboost/LinkMargin.h` | Decode floors, link margin and grades (pure, unit-tested) |
| `src/meshboost/HopPolicy.h` | DM hop stretch rule (pure, unit-tested) |
| `src/meshboost/MeshBoost.{h,cpp}` | Firmware glue: router hooks, settings file, background thread |
| `src/meshboost/ApiProtocol.h` | Port-300 command parser and status JSON (pure, unit-tested) |
| `src/meshboost/MeshBoostModule.{h,cpp}` | Answers the connected app on port 300 |
| `src/graphics/draw/MeshBoostRenderer.cpp` | Link and Battery screens |
| `test/test_outbox_router` | The outbox inside the real router (`pio test -e coverage -f test_outbox_router`, Linux) |
| `test/test_two_api_clients` | A phone and a computer connected at once, through the real API code |
| `test/simulated_mesh/run.py` | Whole nodes on simulated radios, one of them the official 2.7.26 release: messages, the outbox, restarts, and an upgrade from 2.7 settings |
| `test/test_meshboost_*` | Unity suites; CI runs them on the host with `test/meshboost_host/run.sh <Unity checkout>` |

Hooks into upstream code are small and marked with `MESHTASTIC_EXCLUDE_MESHBOOST`. They live in `ReliableRouter.cpp`, `NextHopRouter.cpp`, `Default.cpp`, `GPSUpdateScheduling.cpp`, `Screen.cpp`, `MenuHandler.cpp` and `main.cpp`. Build with `-DMESHTASTIC_EXCLUDE_MESHBOOST=1` to get stock behavior back.

## Upstream and license

All the heavy lifting is the Meshtastic project's work: [meshtastic.org](https://meshtastic.org), [docs](https://meshtastic.org/docs/). This fork is not affiliated with or endorsed by Meshtastic LLC. Meshtastic® is a registered trademark of Meshtastic LLC.

Licensed under GPL-3.0, the same as upstream (see `LICENSE`).
