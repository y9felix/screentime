# screentime

Minimal screen time tracker and CLI report tool for `dwl`, inspired by Android Digital Wellbeing's app activity details view.

Features:
- Event-driven tracking via `dwl`'s `printstatus()` stdout stream (zero polling, no compositor patch)
- Automatic idle pause and resume via `ext-idle-notify-v1`
- Per-app and per-window/tab-title tracking stored in SQLite (`WAL` mode)
- Daily summary with 7-day bar chart and sorted duration list
- Single C99 binary serving both the daemon and CLI reporter

## Requirements

- `wayland-client`
- `wayland-scanner`
- `sqlite`
- C99 compiler (`cc`)
- GNU Make

## Installation

```sh
make
sudo make install
```

## Usage

Wire the daemon into `dwl`'s `-s` startup command so it reads `dwl`'s stdout directly:

```sh
dwl -s 'bar </dev/null & exec screentime daemon'
```

Query usage from the terminal:

```sh
screentime
screentime -d 2026-12-21
screentime -a brave
screentime -t
screentime -w
screentime -n 10
```

Options:
- `-a app`: filter by app substring and show per-title breakdown
- `-d date`: report date in `YYYY-MM-DD` format
- `-f path`: override SQLite database path
- `-n limit`: maximum rows to display
- `-t`: include per-title breakdown under browser apps
- `-w`: aggregate over the last 7 days
- `-v`: print version
- `-h`: print usage

Data is stored at `$XDG_DATA_HOME/screentime/usage.db` (or `~/.local/share/screentime/usage.db`).

## Configuration

Settings are customized in `config.h`:

```sh
cp config.def.h config.h
# edit config.h
make
```

## License

MIT License.
