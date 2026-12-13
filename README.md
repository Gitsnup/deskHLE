# DeskHLE

DeskHLE is a high level emulator for Windows 3.x programs, for Android and for
the desktop. It does not emulate a PC. It loads a 16-bit Windows program (an NE
`.EXE`), interprets its x86 code, and answers the Windows API itself: the
KERNEL, USER and GDI calls act on a virtual screen and a virtual window
manager. The screen is 640x480, and it grows to 800x600 when a program asks
for a window that large.

## What works

- One NE program at a time, with its resources, menu, dialogs and child windows.
- The 3.1 look: teal desktop, grey frames, blue caption bar, menu bar.
- Timers, mouse input and keyboard input.
- Tested with Reversi and with the Windows 3.1 Tetris
  (`win3_TETRISS` from the Internet Archive): the game starts from its menu,
  pieces fall, keys move and rotate them, and the score panel updates.
- Tested with WineMine in both builds from `win1winemine.zip` (ToastyTech):
  `WINEMINE.EXE` for Windows 1.x/2.x and `WINEMNW3.EXE` for Windows 3.x. The
  board draws, a click reveals tiles, a right click places a flag, both menus
  open, and the About and Times dialogs show their text.
- Tested with Cake in both builds from `win1cake.zip` (ToastyTech):
  `CAKE.EXE` for Windows 1.x and `CAKEW3.EXE` for Windows 3.x. The cake draws
  with its text, the Candles menu starts the flickering flames, and both menu
  commands reach the program.
- Tested with Solitaire II (`win3_winsol2` from the Internet Archive): the
  screen grows to 800x600, the menu deals a game, the cards draw, and a click
  moves a card.
- Tested with the Windows 3.1 Palette Test (`MEDLEY_SE160007` from the
  Internet Archive): it reports a 256 colour display, the Palette menu picks
  System, Gray, Color or Random colours, and the Cycle menu animates them.
  Palette entry numbers are kept per pixel, so a palette change recolours the
  screen without a repaint.

## Layout

- `core/` - the emulator: CPU, NE loader, GDI, window manager, Win16 API.
  Portable C99, no dependencies.
- `android/` - the Android app. It imports an `.EXE` or a `.ZIP` and runs one
  program. The core is built as `libdeskhle.so` through the NDK. The program
  screen shows an on-screen key pad (arrows, Space, Enter, Esc, Tab) because a
  phone has no keyboard. A real keyboard also works when one is connected.
  A tap on a program row opens a menu: Open, Options and Delete. The options
  turn the key pad off per program and set the screen size (Auto, fit or
  large). On large, a drag moves the screen because the picture is bigger
  than the view. They are kept in the program folder.
- `desktop/` - a CMake target that builds the same core with the host runner.
- `tools/hostrun.c` - runs an `.EXE`, applies a small script of clicks and key
  presses, and writes the screen to a PNG. This is how the graphics are checked.

## Build

Android, from `android/`:

    ./build.sh

It writes `android/DeskHLE-debug.apk`.

Desktop:

    cmake -S desktop -B build
    cmake --build build

Usage of the desktop runner:

    deskhle TETRIS.EXE out.png "steps=300000,click=55,30,steps=50000,click=65,52,run=300"

## Workflows

- `core.yml` builds the core and the runner.
- `desktop.yml` builds the desktop binary for Linux, macOS and Windows.
- `android.yml` builds the debug APK, and the signed release APK when you start
  the workflow by hand. The key comes from the repository secrets
  `DESKHLE_KEYSTORE_BASE64`, `DESKHLE_STORE_PASSWORD`,
  `DESKHLE_KEY_ALIAS` and `DESKHLE_KEY_PASSWORD`. Make the key with
  `tools/make-keystore.sh`. No key material is kept in the repository.
