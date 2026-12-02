# Movesense Logger App

Desktop application for controlling one Movesense device, recording data, and exporting records.

Movesense firmware version >= 2.3.1 or iFCH is required for this app.

## Run

First install UV (see parent README).

From this directory:

```bash
uv run main.py
```

## Build Your Own Executable

```bash
uv run pyinstaller --windowed --add-data "../common/assets;assets" main.py
```

Use `--onefile` for a single binary. Startup time is usually longer.

`--add-data` bundles the shared logo (`common/assets`); on Linux/macOS use `:` instead of `;` as separator.

Or use `make movesense_logger` from the `apps` directory (builds a single-file executable with the logo bundled, replacing any existing one; `make help` lists all targets).
