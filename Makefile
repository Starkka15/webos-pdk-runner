# webOS PDK Game Runner - Build system
# Requires: arm-none-linux-gnueabi-gcc (PalmPDK cross-compiler), gcc, pkg-config, SDL2, libGL

CROSS = arm-none-linux-gnueabi-gcc
CFLAGS = -std=gnu99 -O2
HOST_CC = gcc

.PHONY: all clean libs display_server

all: display_server libs

# === Host (x86_64) display server ===
display_server: display_server.c pdk_gl_cmd.h pvrtc_decode.h pdk_input.h
	$(HOST_CC) $(CFLAGS) -o $@ display_server.c $$(pkg-config --cflags --libs sdl2) -lGL -lrt -lm

# === ARM libraries ===
libs: libs/libGLES_CM.so libs/libpdl.so libs/libptrace_stub.so

libs/libGLES_CM.so: gles_relay.c pdk_gl_cmd.h
	$(CROSS) $(CFLAGS) -shared -fPIC -Wl,-soname,libGLES_CM.so -o $@ $< -lrt -ldl

libs/libpdl.so: pdl_stub.c
	$(CROSS) $(CFLAGS) -shared -fPIC -o $@ $<

libs/libptrace_stub.so: ptrace_stub.c
	$(CROSS) $(CFLAGS) -shared -fPIC -o $@ $<

clean:
	rm -f display_server libs/libGLES_CM.so libs/libpdl.so libs/libptrace_stub.so libs/libcrash_handler.so
