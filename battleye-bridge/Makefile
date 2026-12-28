# Optional BattlEye Box64 Sidecar Bridge for ARM64 Unturned Dedicated Server
#
# - libdl.so.2.so (ARM64) intercepts Unturned's DllImport("libdl.so.2") call when loading BEServer_x64.so.
# - beserver_sidecar_x64 (x86_64) runs unmodified BEServer_x64.so inside a tiny isolated box64 child process.
#
# On an ARM64 Linux host with x86_64 cross-compiler installed (sudo apt-get install gcc-x86-64-linux-gnu):
#   make all
#   make install PREFIX=$HOME/unturned_native
#
# Or build the ARM64 shim on ARM64 (`make arm64`) and the x86_64 sidecar on any x86_64 Linux box (`make x64`).

CC_ARM64 ?= gcc
CC_X64   ?= x86_64-linux-gnu-gcc
CFLAGS   ?= -O2 -Wall -Wextra
PREFIX   ?= $(HOME)/unturned_native

.PHONY: all arm64 x64 install clean

all: arm64 x64

arm64: libdl.so.2.so

x64: beserver_sidecar_x64

libdl.so.2.so: libbeserver_bridge_arm64.c be_bridge_proto.h
	$(CC_ARM64) $(CFLAGS) -fPIC -shared -o $@ libbeserver_bridge_arm64.c -ldl -lpthread

beserver_sidecar_x64: beserver_sidecar_x64.c be_bridge_proto.h
	$(CC_X64) $(CFLAGS) -o $@ beserver_sidecar_x64.c -ldl -lpthread

install: libdl.so.2.so beserver_sidecar_x64
	install -d "$(PREFIX)/lib" "$(PREFIX)/bin"
	install -m 0755 libdl.so.2.so "$(PREFIX)/lib/libdl.so.2.so"
	ln -sf libdl.so.2.so "$(PREFIX)/lib/liblibdl.so.2.so"
	install -m 0755 beserver_sidecar_x64 "$(PREFIX)/bin/beserver_sidecar_x64"

clean:
	rm -f libdl.so.2.so beserver_sidecar_x64
