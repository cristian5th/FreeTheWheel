# FreeTheWheel for macOS

A macOS and Apple Silicon adaptation of [Feral Interactive's FreeTheWheel](http://support.feralinteractive.com/en/faqs/free_the_wheel/), based on [jackhumbert's fork](https://github.com/jackhumbert/FreeTheWheel).

## Supported wheels

- Logitech G27
- Logitech Driving Force GT (DFGT)

The DFGT native-mode support provides 900° steering rotation, wheel buttons, and pedal input.

## Requirements

- macOS with the Xcode command-line tools (C++ compiler and Make).
- A supported Logitech wheel.
- Homebrew `blueutil` is optional and is used only for the configured Magic Trackpad recovery.

Install the optional Bluetooth utility with:

```sh
brew install blueutil
```

## Build

```sh
make
```

## Run

Connect the wheel, then run:

```sh
./FreeTheWheel
```

Leave FreeTheWheel running while using the wheel. The process keeps the HID session active so games continue receiving steering, button, and pedal input. Press ENTER to exit.

Run the program again after restarting macOS or reconnecting the wheel. On some systems, if the first launch does not retain the native wheel interface, quit and launch it once more.

## Bluetooth Magic Trackpad recovery

On systems where starting FreeTheWheel makes the configured Magic Trackpad unresponsive, the program can disconnect and reconnect that one configured Trackpad. It searches for `blueutil` at `/opt/homebrew/bin/blueutil` and `/usr/local/bin/blueutil`.

This is deliberately limited to the Bluetooth address configured in `main.cpp`. It does not reconnect other mice or trackpads and does not intentionally disconnect or modify the Magic Keyboard. If `blueutil` is missing, this optional step is skipped.

## Force feedback

Experimental ETS2/ATS telemetry-driven force feedback is under development on a separate development branch. It is not part of the stable `master` build and should not be considered a validated release feature.

## Credits

Based on Feral Interactive's FreeTheWheel and jackhumbert's FreeTheWheel.
