# webos-pdk-runner

Run ARM webOS PDK games on x86_64 Linux via QEMU user-mode emulation with SHM-based GL, input, and audio relay.

## How it works

Launches ARM webOS PDK binaries under `qemu-arm` user-mode emulation, relaying OpenGL ES calls through shared memory to a native x86_64 display server, and forwarding touch/button input back. Audio is relayed via a custom pipe.

## Usage

```bash
./run.sh /path/to/game

# From a launcher script:
python3 launcher.py
```

## Components

- `display_server.c` — Native X11 display that renders GLES frames relayed from the emulated ARM binary
- `gles_relay.c` — SHM-based GLES command relay (client-side, runs under QEMU)
- `pdl_stub.c` — Stub for Palm PDK APIs
- `ptrace_stub.c` — PTRACE relay for specific syscalls
- `launcher.py` — Python launcher for browsing and running games

## Dependencies

- `qemu-arm` (user-mode)
- `libgl1-mesa-dev` (or equivalent)
- `libsdl2-dev`
- ARM sysroot with webOS PDK libraries

## License

MIT
