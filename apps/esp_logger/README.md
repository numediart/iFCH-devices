# ESP Logger App

Desktop controller for iFCH ESP logger hardware and Movesense recording workflows.

## Run

First install UV (see parent README).

From this directory:

```bash
uv run main.py
```

## Browse existing device logs

For advanced recovery, open **Settings** and select **Browse device logs** while
the iFCH device is connected, not recording, and no download is in progress.
The browser includes archived logs (whose names start with `_`). Choose one
log, enter the required record information, and save it to the configured output
directory. Streaming is paused while browsing and restored if you cancel.

The usual export creates a raw ZIP and converted output. As with a normal
recording export, it archives an unarchived device log and copies and deletes
the device error log. A log that is already archived is not archived again.
After a successful download the application shows its final success screen.

## Update firmware

Connect the iFCH logger via USB while it is not recording, streaming, or
transferring data. In **Settings**, select **Update firmware**, confirm the
warning, and choose the ESP32-S3 application `.bin` from a compatible ESP-IDF
build. The image is created by `make firmware`; the application image is
written at `0x10000`. Do not select a merged full-flash image.
The bootloader and partition table are not updated, so they must already be
compatible with the selected application.
If a sensor scan is running, the update waits for it to finish.

Keep the device connected and the app open until the update finishes. The app
includes the Python esptool library. A result screen appears when the update
finishes; acknowledge it to resume device discovery.
If flashing fails, reconnect the device and retry; it may need to be placed in
download mode using the board's boot/reset controls. A device that no longer
starts cannot be detected by this app and may require external recovery.

## Build Your Own Executable

```bash
uv run pyinstaller --windowed --collect-all esptool --add-data "../common/assets;assets" main.py
```

Use `--onefile` for a single binary. Startup time is usually longer.

`--add-data` bundles the shared logo (`common/assets`); on Linux/macOS use `:` instead of `;` as separator.

Or use `make esp_logger` from the `apps` directory (builds a single-file executable with the logo bundled, replacing any existing one; `make help` lists all targets).
