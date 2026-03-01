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

# Find the game binary (ELF ARM executable in the app directory)
GAME_BIN=""
for f in "$GAME_DIR"/*; do
    if [ -f "$f" ] && file "$f" 2>/dev/null | grep -q "ELF.*ARM"; then
        GAME_BIN="$f"
        break
    fi
done

if [ -z "$GAME_BIN" ]; then
    echo "Error: No ARM binary found in $GAME_DIR"
    exit 1
fi

GAME_NAME=$(basename "$GAME_BIN")
echo "Game: $GAME_NAME"
echo "Dir:  $GAME_DIR"
echo "Libs: $LIBS_DIR"

# Clean up stale SHM
rm -f /dev/shm/webos_pdk_fb /dev/shm/webos_pdk_gl /dev/shm/webos_pdk_input /dev/shm/webos_pdk_audio 2>/dev/null

# Start display server
echo "Starting display server..."
"$RUNNER_DIR/display_server" $SERVER_FLAGS &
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
echo "Launching $GAME_NAME via QEMU..."
cd "$GAME_DIR" && \
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
LD_LIBRARY_PATH="$LIBS_DIR" \
qemu-arm -L "$SYSROOT" \
  -s 16M \
  -E LD_LIBRARY_PATH="$LIBS_DIR" \
  -E LD_PRELOAD="$LIBS_DIR/libptrace_stub.so" \
  -E SDL_VIDEODRIVER=dummy \
  -E SDL_AUDIODRIVER=dummy \
  "./$GAME_NAME"

echo "Game exited."
