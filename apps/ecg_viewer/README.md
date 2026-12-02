# ECG Viewer

Desktop viewer for iFCH ECG recordings stored in Movesense record format (`h5`).

## Source layout

- `main.py`: application window and entry point
- `src/views.py`: settings and ECG monitoring views
- `src/r_peaks.py`: ECG peak detection and RR filtering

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

Or use `make ecg_viewer` from the `apps` directory (builds a single-file executable with the logo bundled, replacing any existing one; `make help` lists all targets).
