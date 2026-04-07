#!/bin/bash
# webOS PDK Game Runner — Launch script
#
# Usage: ./run.sh <game_app_id_or_path> [display_server_flags]
#
# Examples:
#   ./run.sh 4765                    # Classic Invaders
#   ./run.sh 1005820                 # SDL Sopwith
#   ./run.sh 5337                    # Tetrominos
#   ./run.sh 9208 -gl                # Angry Birds HD (GL mode)
#   ./run.sh /path/to/game/dir       # Custom path

RUNNER_DIR="$(cd "$(dirname "$0")" && pwd)"
GAMES_DIR="$HOME/Games/webos/apps"
LIBS_DIR="$RUNNER_DIR/libs"
SYSROOT="/opt/PalmPDK/arm-gcc/arm-none-linux-gnueabi/libc"

# Parse arguments
GAME_ARG="$1"
shift
SERVER_FLAGS="$@"

if [ -z "$GAME_ARG" ]; then
    echo "Usage: $0 <app_id_or_path> [server_flags]"
    echo ""
    echo "Available games:"
    for d in "$GAMES_DIR"/*/; do
        id=$(basename "$d")
        appdir=$(find "$d" -name appinfo.json -exec dirname {} \; 2>/dev/null | head -1)
        if [ -n "$appdir" ]; then
            name=$(grep -o '"title"[[:space:]]*:[[:space:]]*"[^"]*"' "$appdir/appinfo.json" 2>/dev/null | head -1 | sed 's/.*"\([^"]*\)"/\1/')
            echo "  $id  $name"
        fi
    done
    exit 1
fi

# Resolve game directory
if [ -d "$GAME_ARG" ]; then
    GAME_DIR="$GAME_ARG"
elif [ -d "$GAMES_DIR/$GAME_ARG" ]; then
    # Find the actual app directory (contains the binary)
    GAME_DIR=$(find "$GAMES_DIR/$GAME_ARG" -name appinfo.json -exec dirname {} \; 2>/dev/null | head -1)
else
    echo "Error: Game not found: $GAME_ARG"
    exit 1
fi

if [ -z "$GAME_DIR" ] || [ ! -d "$GAME_DIR" ]; then
    echo "Error: Could not find game directory for: $GAME_ARG"
    exit 1
fi

# Find the game binary — first try appinfo.json "main" field, then scan for ARM ELF
GAME_BIN=""
if [ -f "$GAME_DIR/appinfo.json" ]; then
    MAIN_FIELD=$(grep -o '"main"[[:space:]]*:[[:space:]]*"[^"]*"' "$GAME_DIR/appinfo.json" | sed 's/.*"\([^"]*\)"/\1/')
    if [ -n "$MAIN_FIELD" ] && [ -f "$GAME_DIR/$MAIN_FIELD" ]; then
        GAME_BIN="$GAME_DIR/$MAIN_FIELD"
    fi
fi
if [ -z "$GAME_BIN" ]; then
    # Fallback: scan for ARM ELF in top-level and one level deep
    for f in "$GAME_DIR"/* "$GAME_DIR"/*/*; do
        if [ -f "$f" ] && file "$f" 2>/dev/null | grep -q "ELF.*ARM"; then
            GAME_BIN="$f"
            break
        fi
    done
fi

if [ -z "$GAME_BIN" ]; then
    echo "Error: No ARM binary found in $GAME_DIR"
    exit 1
fi

# Ensure execute permission (IPK extraction may strip it)
chmod +x "$GAME_BIN" 2>/dev/null

GAME_NAME=$(basename "$GAME_BIN")

# Load per-game config from games.cfg
GAME_ID=$(basename "$(echo "$GAME_DIR" | grep -oP 'apps/\K[0-9]+')" 2>/dev/null)
GAME_FLAGS=""
if [ -n "$GAME_ID" ] && [ -f "$RUNNER_DIR/games.cfg" ]; then
    CFG_LINE=$(grep "^${GAME_ID}|" "$RUNNER_DIR/games.cfg" | head -1)
    if [ -n "$CFG_LINE" ]; then
        GAME_FLAGS=$(echo "$CFG_LINE" | cut -d'|' -f2)
        GAME_NOTES=$(echo "$CFG_LINE" | cut -d'|' -f3)
        if [ -n "$GAME_NOTES" ]; then
            echo "Config: $GAME_NOTES"
        fi
    fi
fi

# Merge: command-line flags override, game config flags are base
ALL_FLAGS="$GAME_FLAGS $SERVER_FLAGS"

echo "Game: $GAME_NAME"
echo "Dir:  $GAME_DIR"
echo "Libs: $LIBS_DIR"
if [ -n "$GAME_FLAGS" ]; then
    echo "Game flags: $GAME_FLAGS"
fi

# Clean up stale SHM
rm -f /dev/shm/webos_pdk_fb /dev/shm/webos_pdk_gl /dev/shm/webos_pdk_input /dev/shm/webos_pdk_audio 2>/dev/null

# Detect rotation from flags — set screen env vars for SDL override
SCREEN_W=1024
SCREEN_H=768
if echo "$ALL_FLAGS" | grep -qi "\-rotate CW\|\-rotate CCW"; then
    SCREEN_W=768
    SCREEN_H=1024
fi

# Start display server
echo "Starting display server..."
"$RUNNER_DIR/display_server" $ALL_FLAGS &
SERVER_PID=$!
sleep 0.5

# Check server started
if ! kill -0 $SERVER_PID 2>/dev/null; then
    echo "Error: Display server failed to start"
    exit 1
fi

# Monitor the display server — if it dies, kill the game
(while kill -0 $SERVER_PID 2>/dev/null; do sleep 0.5; done; kill 0 2>/dev/null) &
MONITOR_PID=$!

# Cleanup on exit
cleanup() {
    echo ""
    echo "Shutting down..."
    kill $MONITOR_PID 2>/dev/null
    kill $SERVER_PID 2>/dev/null
    wait $SERVER_PID 2>/dev/null
    rm -f /dev/shm/webos_pdk_fb /dev/shm/webos_pdk_gl /dev/shm/webos_pdk_input /dev/shm/webos_pdk_audio 2>/dev/null
}
trap cleanup EXIT INT TERM

# Run the game via QEMU in foreground
# Use relative path from GAME_DIR (handles nested binaries like skob2/skob2.exe)
GAME_REL="${GAME_BIN#$GAME_DIR/}"
GAME_ABS="$(cd "$GAME_DIR" && realpath "$GAME_REL")"
echo "Launching $GAME_REL via QEMU..."
cd "$GAME_DIR"

PRELOAD="$LIBS_DIR/libptrace_stub.so:$LIBS_DIR/libprocself_fix.so:$LIBS_DIR/libcrash_handler.so"

# Detect PIE (DYN) binaries — need explicit ld-linux loader
ELF_TYPE=$(file "$GAME_BIN" 2>/dev/null)
if echo "$ELF_TYPE" | grep -q "shared object"; then
    echo "(PIE binary detected, using ld-linux loader)"
    LOADER="$SYSROOT/lib/ld-linux.so.3"
    QEMU_TARGET="$LOADER ./$GAME_REL"
else
    QEMU_TARGET="./$GAME_REL"
fi

SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
LD_LIBRARY_PATH="$LIBS_DIR" \
qemu-arm -L "$SYSROOT" \
  -s 16M \
  -E LD_LIBRARY_PATH="$LIBS_DIR" \
  -E LD_PRELOAD="$PRELOAD" \
  -E SDL_VIDEODRIVER=dummy \
  -E SDL_AUDIODRIVER=dummy \
  -E WEBOS_GAME_EXE="$GAME_ABS" \
  -E WEBOS_SCREEN_W="$SCREEN_W" \
  -E WEBOS_SCREEN_H="$SCREEN_H" \
  $QEMU_TARGET

echo "Game exited."
