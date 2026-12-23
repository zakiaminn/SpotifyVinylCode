# Spotify Vinyl Display

A little display that shows whatever's playing on Spotify. The plan is album art on a
64x64 LED matrix made to look like a spinning record, in a 3D printed case. Building it
as a gift, so it has to be easy to set up from her side once it's shipped.

This repo is the ESP32 firmware, the "Link Spotify" web page, the enclosure files, plus
notes on how it all fits together and every command I actually used, so I don't have to
relearn this next time.

Right now it connects to WiFi through a setup portal, pulls the now-playing track from
Spotify, and shows it as a spinning record on the LED panel with the album cover as the
label in the middle. When nothing's playing the record turns into a clock.

## Hardware

- ESP32-WROOM-32 dev board, 38 pin, USB-C. The USB-serial chip on it is a CP2102.
- On my Mac it shows up as `/dev/cu.usbserial-0001`. macOS already had the driver, so
  nothing to install there.
- P3 64x64 HUB75 RGB LED panel (192x192mm).
- 5V 6-8A barrel power brick, into a barrel-to-screw-terminal adapter. The panel's power
  cable goes straight to that, never through the ESP32.
- 15 female-to-female jumpers from the panel's input socket (JIN) to the ESP32 pins. No
  breadboard, the board is too wide for one anyway.
- A 16 mm momentary metal push button in the side of the case. Once the back's on nobody
  can reach BOOT, so this is her only button. Tap it to turn the screen off or back on,
  hold it 3 seconds to reopen the setup portal.

### Panel wiring

Pin map lives in `include/panel_pins.h`. With the USB port on the left, the colour wires
all go on the top row and the control wires on the bottom row.

| Panel | ESP32 | Panel | ESP32 |
|---|---|---|---|
| R1 | D25 | A | D23 |
| G1 | D26 | B | D19 |
| B1 | D27 | C | D5 |
| R2 | D14 | D | TX2 (GPIO 17) |
| G2 | D12 | E | D18 |
| B2 | D13 | CLK | RX2 (GPIO 16) |
| GND | GND | LAT | D4 |
| | | OE | D15 |

### Side button wiring

Two wires, no resistor. The ESP32 has a pull-up built in on that pin.

| Button | ESP32 |
|---|---|
| one lug | D32 |
| other lug | any free GND (or the - side of the screw terminal if they're all taken) |

It's a plain switch so it doesn't matter which lug goes where. If it has three lugs, use
COM and NO. Easiest way: cut a female-female jumper in half, solder the cut ends to the
lugs with heat shrink over them, and push the plug ends onto the pins. The firmware still listens
to BOOT too, so either one works. To test before the button shows up, touch a jumper
between D32 and GND.

What it does:

- Tap (let go within a second): screen off, tap again for on. It's just brightness 0, the
  board keeps checking Spotify behind it, so the cover's already current when it comes
  back. Not saved, so if the power cuts out it comes back on.
- Hold 3 seconds: setup portal, same as BOOT. Turns the screen on first if it was off.
- Anything between 1 and 3 seconds does nothing, so giving up on a hold doesn't flip the screen.
- The buttons get read in their own little task every 10 ms. Before that they were only
  checked between Spotify requests, so a quick tap mid-request would've been missed.
  Timings are `TAP_MAX_MS` and `HOLD_MS` at the top of `src/main.cpp`.

## The stack

- VS Code with the PlatformIO extension. PlatformIO is what handles the ESP32 compiler,
  flashing the board, and pulling in libraries. Way cleaner than the Arduino IDE for this.
- PlatformIO's command line tool isn't on my PATH, so I call it with the full path:
  `~/.platformio/penv/bin/pio`. If I'd rather click buttons, the same actions are in the
  VS Code bottom bar (checkmark = build, arrow = upload, plug icon = serial monitor).
- Libraries: WiFiManager (setup portal), ArduinoJson, ESP32-HUB75-MatrixPanel-I2S-DMA
  (drives the panel), Adafruit GFX, TJpg_Decoder (decodes the album art JPEG).
- One thing to remember: the ESP32 only does 2.4GHz WiFi. Not 5GHz.

## What's in here

```
platformio.ini            board, port, libraries, and the two build targets
src/main.cpp              the real firmware (target "esp32dev"): wifi, spotify, cover download
src/vinyl.cpp             draws the record: grooves, shine, the cover label, the clock, the corner heart
include/vinyl.h           what main.cpp can ask vinyl.cpp to do
src/panel_test.cpp        panel wiring test, colours + border + pixel sweep (target "paneltest")
include/panel_pins.h      which ESP32 pin goes to which panel pin
include/secrets.h         spotify client id. gitignored
include/secrets.example.h blank template of secrets.h (safe to commit)
docs/index.html           the "Link Spotify" page, hosted on GitHub Pages
enclosure/                3D printed case: generator script, STLs, preview renders
```

## Commands I use

Check the board is actually connected. When I plug the ESP32 in, a new
`/dev/cu.usbserial-0001` shows up in this list. If nothing new shows up it's almost always
a charge-only USB cable, so swap for a data cable.

```
ls /dev/cu.*
```

Build (compile without flashing):

```
~/.platformio/penv/bin/pio run -d /Users/zak/Projects/SpotifyVinylCode -e esp32dev
```

Flash it onto the board:

```
~/.platformio/penv/bin/pio run -d /Users/zak/Projects/SpotifyVinylCode -e esp32dev -t upload
```

Flash the panel wiring test instead (swap back to `esp32dev` after):

```
~/.platformio/penv/bin/pio run -d /Users/zak/Projects/SpotifyVinylCode -e paneltest -t upload
```

Watch what the board is printing over serial (115200 baud):

```
~/.platformio/penv/bin/pio device monitor -p /dev/cu.usbserial-0001 -b 115200
```

Close the serial monitor before flashing, otherwise the port's busy and the upload fails.

## How the Spotify login works

This is the part that confused me, so writing it down:

- The Client ID only identifies the app. It does NOT decide whose music shows up.
- The refresh token is what's tied to a specific account. And a refresh token is created
  for whoever is logged into Spotify at the moment they click "Agree" in the browser.
- It uses PKCE, so there's no Client Secret anywhere. Not in the page, not on the board.
  The Client ID being public is fine, that's how PKCE is meant to work.
- To link an account: open https://zakiaminn.github.io/SpotifyVinylCode/, tap Link
  Spotify, Agree. The page shows "Linked as <name>" and a link code (the refresh token).
- To get that code onto the board: hold the side button for 3 seconds, join the "Vinyl-Setup" WiFi
  on a phone, tap Setup, paste the code into "Spotify link code", Save, Exit.
- The board saves the code in flash. Spotify can hand back a new one each time the board
  refreshes, and the board saves that too. So the code only lives in one place: the board.
  Don't reuse an old copy of it somewhere else.
- If the panel says "Spotify needs relink" (she revoked access or changed her password),
  just do the link steps again. No reflashing.
- In the Spotify dashboard the redirect URI has to be exactly
  `https://zakiaminn.github.io/SpotifyVinylCode/`, and while the app is in development
  mode her account email has to be added under User Management or Spotify blocks her.

## What I built, in order

1. Blink test. Flashed a blinking LED + serial print just to prove Mac to cable to board
   all works before touching anything real.
2. WiFi. Connect to my network and print the IP.
3. Spotify. Refresh-token auth, poll now-playing every 5s, print it over serial. First
   real proof the whole backend works.
4. WiFi setup portal. Ripped out the hardcoded WiFi and put in WiFiManager. Now if the
   board can't connect (like when it's at a new place) it makes its own hotspot called
   "Vinyl-Setup". You join it from a phone, pick your network, done. No reflashing. To
   reopen the portal later, hold the BOOT button for 3 seconds while it's running. Later
   I added the side button (D32) that does the same thing, since BOOT ends up sealed in the case.
5. Spotify link page + PKCE. Dropped the Client Secret, the refresh token moved from the
   code into flash, and it's set through the portal using the code from the link page.
6. LED panel. Wired it, proved the wiring with the panel test, then the main firmware
   started drawing the album cover. The panel also shows "Connecting",
   "Join WiFi Vinyl-Setup", and "Spotify not linked" so she's never staring at a black square.
7. The record look. Black vinyl with grooves and a light reflection that stays put, the
   cover as an upright 41px label in the middle, and two faint light streaks that sweep
   around the grooves at 8 RPM so you can tell it's spinning. It spins up when you hit
   play and coasts to a stop when you pause, like a turntable. The drawing runs on the
   ESP32's second core, so checking Spotify every 5 seconds never makes it stutter.
8. The personal bit. A tiny heart in the top right corner (the one spot the
   record doesn't cover), and "made with love, - z" for 4 seconds every time it powers on.
9. The clock. When nothing's playing (or it's been paused for a minute) the record gets a
   baby pink label with yellow hands and hour marks, her favourite colours. The time comes off the internet
   once it's on WiFi, so there's nothing to set. If it can't get the time yet you just see
   the face with no hands. Podcasts and local files show the clock too, since there's no
   album cover to draw.

### Tweaking the look

Everything is at the top of `src/vinyl.cpp`: `VINYL_BASE` and `GROOVE_DEPTH` for the
vinyl, `SHINE` for the reflection, `STREAK` and `STREAK_WIDTH` for the moving light,
`RPM` for spin speed, `SHARPEN` for how crisp the cover text is. Overall brightness is
`BRIGHTNESS` at the top of `src/main.cpp`. The clock colours are the `CLOCK_` lines in
`vinyl.cpp`, and `PAUSED_CLOCK_MS` in `main.cpp` is how long it stays paused before the clock
takes over. The clock is set to UK time (`TIMEZONE` in `main.cpp`), so it'll look 5+ hours
off when I test it in Canada. It switches to BST and back by itself. The startup message is the `showMessage` line
in `setup()`, and the corner heart is drawn as a little `#`/`.` grid in `vinyl.cpp`.

## Stuff that tripped me up

Notes so future me doesn't waste time on the same things:

- Use a data USB cable, not a charge-only one. That's the number one reason the Mac won't
  see the board.
- The ESP32 is 2.4GHz WiFi only. No 5GHz networks.
- On boot the serial monitor spits out a bunch of garbage and lines like
  `ets ... / try 0x400805e4`. That's normal. It's the boot ROM printing at a different
  baud rate. It is not a crash. I panicked over it once and the board was totally fine.
- Do NOT hold the BOOT button while resetting or powering on the board. That drops the
  chip into firmware-download mode instead of running the app, which is why the setup
  portal didn't open the first time I tried. Hold BOOT for 3 seconds while it's already
  running instead. That's also why the side button is on D32 and not wired to BOOT's
  pin: if she's holding it while plugging in, nothing weird happens.
- The panel has two sockets. Wires go into JIN (the arrows on the back point away from it),
  not JOUT. Data into JOUT goes nowhere.
- On my panel the D pin is printed as "GND" on the board. It isn't ground (checked with a
  multimeter, no beep). It's D, and a 64x64 panel needs it.
- TX2 and RX2 on the ESP32 are GPIO 17 and 16. The board labels them by their serial
  name, not the number, so they're easy to mix up.
- Spotify's 64px album art is way too compressed, the text on covers turns to mush. Using
  the 300px one and shrinking it on the board (averaging blocks of pixels, then a bit of
  sharpening) made a huge difference.
- Rotating text at this size is unreadable, each letter stroke is 1-2 LEDs and lands
  between pixels at an angle. That's why the label stays upright and the grooves show the spin.
- The panel library already does brightness correction on every colour (CIE1931). I added
  my own gamma on top for a while and it crushed the cover's colours. Only the vinyl gets
  the extra darkening now so it reads as black.
- Phone photos of the panel in a dark room lie. The camera overexposes it and everything
  looks way brighter and bluer than it is in person.
- The ESP32 is too wide for a normal breadboard. It either covers every hole or the pins
  land in the power rail, which shorts them all together. Jumpers straight onto the pins.

## Secrets

The only thing in `include/secrets.h` now is the Spotify Client ID, and it's gitignored
anyway. WiFi comes from the portal and the Spotify link code is stored on the board. To
set it up on a fresh checkout, copy `secrets.example.h` to `secrets.h` and fill in the
Client ID.

## What's left

- Power the ESP32 from the brick too (brick + to VIN, - to GND), so it runs without the Mac.
- Get her to link her Spotify (send her the link page) and paste her code in through the portal.
- Solder the jumpers so nothing rattles loose in shipping.
- Fit the 16 mm side button (D32 to GND) in the hole on the right side of the case.
- Print the enclosure and hide the back so all she deals with is power and WiFi.
