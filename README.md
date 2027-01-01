# Satisfactory CYD display

A touchscreen status display for [Satisfactory](https://www.satisfactorygame.com/)
on a 2.8" ESP32 "Cheap Yellow Display" (CYD). It shows live data from your
running game on five pages: power grid, Space Elevator, resource sink, trains
and drones.

![The display showing its drones page](docs/display.jpg)

## What you need

- A 2.8" CYD board (ESP32-2432S028), with one or two USB ports
- A USB cable that carries data, not just power
- Satisfactory on a Windows PC, with the Ficsit Remote Monitoring mod
- A 2.4 GHz Wi-Fi network. The ESP32 cannot join 5 GHz networks.

## How it works

```
Satisfactory + mod  -->  frm_relay.py  -->  home network  -->  CYD
 (localhost:8082)      (same PC, port 8090)  (Wi-Fi 2.4 GHz)
```

The mod publishes the game's data on the PC. The relay, a small Python script,
trims it down to what the display needs. The PC can be wired or on Wi-Fi, but
it must be on the same router as the CYD, and not on a guest network. Once it
is set up, nothing needs internet access.

| Folder      | What it is                                     |
|-------------|------------------------------------------------|
| `firmware/` | PlatformIO project for the CYD (version 0.4.1) |
| `relay/`    | Python script for the gaming PC (version 0.2.0) |

# Setup

## 1. Install the mod

1. Install the Satisfactory Mod Manager from ficsit.app.
2. In the Mod Manager, install **Ficsit Remote Monitoring**.
3. Start the game from the Mod Manager and load your save.
4. Set the mod's port to 8082 (its default, 8080, is often taken by other
   software): in the game's main menu open **Mods**, pick Ficsit Remote
   Monitoring, and change **Web Server Port** to `8082`. The relay expects
   8082; to use another port start it with `--frm http://localhost:PORT`.
5. Open chat and type `/frm http start`. The mod's web server is off until you
   do this. The mod has an auto-start setting (`Web_Autostart`) if you want to
   skip this step each session; see the mod's own documentation for where to
   set it.
6. Check it: open `http://localhost:8082/getPower` in a browser on the gaming
   PC. You should see a block of text starting with `[{"CircuitGroupID"`.

## 2. Run the relay on the gaming PC

1. Install Python 3 from python.org if you don't have it. Tick "Add Python to
   PATH" in the installer.
2. Download this repository: **Code > Download ZIP** at the top of this page,
   then unzip it. Or run `git clone https://github.com/caryjmiller/satisfactory_cyd`.
3. In the `relay` folder, double-click `start_relay.bat`. Leave the window open while you play.
4. Windows will ask whether Python may accept network connections the first
   time. Allow it on **Private** networks. If you missed the prompt, run this
   once in PowerShell as administrator:

   ```powershell
   New-NetFirewallRule -DisplayName "FRM relay" -Direction Inbound -Protocol TCP -LocalPort 8090 -Action Allow -Profile Private
   ```

5. Check it: open `http://localhost:8090/` in a browser. `"game": true` means
   the relay is reading the game.

To test without the game, double-click `start_relay_demo.bat` instead. It
serves animated fake data, including a fuse trip, a derailed train and a drone
port out of fuel every few seconds.

## 3. Find the PC's address

Run `ipconfig` in a Command Prompt and note the **IPv4 Address** of your
network adapter, for example `192.168.1.50`. Routers can hand out a different
address after a restart, so reserve this address for the PC in your router's
DHCP settings if the display later reports "RELAY NOT FOUND".

## 4. Build and flash the firmware

1. Install VS Code and the PlatformIO IDE extension.
2. Open the `firmware` folder in VS Code.
3. In `firmware/include`, copy `config.example.h` and name the copy `config.h`.
   In `config.h`, set `WIFI_SSID`, `WIFI_PASSWORD` and `RELAY_HOST` (the address
   from step 3). Git ignores `config.h`, so your password is not uploaded.
4. Plug the CYD into the PC with a data-capable USB cable.
5. Click **Upload** (the arrow in the bottom bar).

The default build is for the 2.8" board with two USB ports. For the original
single-USB board, open the PlatformIO panel (the alien icon on the left) and
choose **cyd > General > Upload**.

If you have PlatformIO Core installed for the command line, these do the same
from the `firmware` folder. If Windows says `pio` is not recognized, use the
Upload button instead.

```bash
pio run -t upload
```

```bash
pio run -e cyd -t upload
```

If the upload cannot find the board, install the CH340 USB driver. If it finds
the board but fails to connect, hold the BOOT button while the upload starts.

## 5. First start

The display shows five colour bars for three seconds, then connects.

| Screen message        | Meaning                                              |
|-----------------------|------------------------------------------------------|
| CONNECTING TO WI-FI   | Wrong Wi-Fi name or password, or a 5 GHz-only network |
| RELAY NOT FOUND       | Relay not running, wrong `RELAY_HOST`, or firewall   |
| WAITING FOR GAME      | Relay is fine; game closed or `/frm http start` not typed |

There are five pages: power grid, Space Elevator, resource sink, trains and
drones. To change page, tap a tab along the bottom (PWR, ELV, SNK, TRN, DRN),
swipe left or right, or tap the left or right edge of the screen for the
previous or next page. The current page's tab is solid cyan.

The word at the top right shows the link: ONLINE (cyan) for live data,
STANDBY (amber) while waiting for the game, OFFLINE (red) with no connection.
When a fuse is tripped or a train or drone needs attention, that page's tab
blinks red on every page, and the board's LED blinks red (turn that off with
`LED_ALERTS 0`).

If tapping a tab selects the wrong page, the touch calibration is off; see
"Touch is off" below. Swiping still works in the meantime.

The drones page counts drone ports that have their own drone. A drone is
flagged when its port reports "Not Enough Fuel" or "Cannot Unload". If the
page says NO DRONES while you have drones, check that the relay on the PC is
version 0.2.0 (it prints its version when it starts).

## Each time you play

1. Start the game and load your save.
2. Type `/frm http start` in the game chat, unless you turned on auto-start.
3. Double-click `start_relay.bat`.

## Troubleshooting

### Display looks wrong

The colour bars at start-up are labelled RED, GREEN, BLUE, CYAN, WHITE.

- **Colours look like a photo negative:** in `platformio.ini`, under
  `[env:cyd2usb]`, change `-DTFT_INVERSION_OFF=1` to `-DTFT_INVERSION_ON=1`.
- **Red and blue are swapped:** change `-DTFT_RGB_ORDER=TFT_BGR` to
  `-DTFT_RGB_ORDER=TFT_RGB`.
- **Blank white or garbled screen:** you may have the single-USB board; build
  with `-e cyd`.
- **Image is upside down in the case:** set `SCREEN_ROTATION` to `3` in
  `config.h`.

Two-USB boards have shipped with more than one panel type, so one of these
changes is commonly needed.

### Touch is off

Hold a finger on the screen while the colour bars are showing to open the
touch test. It draws a dot where it thinks you are touching and prints the raw
readings.

- **Dot is mirrored left-to-right:** set `TOUCH_SWAP_LEFT_RIGHT` to `1`.
- **Dot is offset or doesn't reach the edges:** touch each corner, note the
  smallest and largest raw X and Y, and put them in the four `TOUCH_RAW_`
  settings.

Press the board's RST button to leave the touch test.

### Numbers look wrong or stay at zero

The relay window prints a warning the first time the mod stops sending a field
it expects, for example after a mod update. Include that text if you open an
issue. The relay has been used with a live game on mod version 1.5.6; other versions
are untested.

### It worked before, and now says RELAY NOT FOUND

The PC's address has probably changed. Run `ipconfig` again, put the new address
in `config.h` and upload, then reserve the address in your router.

### Trains parked on purpose show as alerts

They shouldn't: self-driving trains with no timetable are ignored by default.
To include them, start the relay with `--alert-no-timetable`.

## What has been tested

- **Two-USB board:** firmware 0.4.0 runs with live data from mod version 1.5.6.
  Version 0.4.1 only changes labels and spacing on the power page and the
  settings file; it compiles but has not been run on a board yet.
- **Single-USB board:** compiles, but has not been run on a board.
- **Relay:** 17 unit tests pass. To run them, use `python -m unittest` in
  `relay/`.

## Credits

The typeface is Rajdhani (Copyright 2014 Indian Type Foundry), used under the
SIL Open Font License 1.1; see `firmware/include/fonts/OFL.txt`.

Unofficial fan project, not affiliated with or endorsed by Coffee Stain Studios.
