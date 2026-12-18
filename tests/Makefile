CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -I../core -I../linux/include -I/usr/include/SDL2
LDFLAGS ?= -lmgba -lz -lSDL2 -lpthread

all: test_protocol test_turbo test_features test_linkboy_fixes test_companion_quetzal test_real_rom
	./test_protocol
	./test_turbo
	./test_features
	./test_linkboy_fixes
	./test_companion_quetzal
	./test_real_rom

test_protocol: test_protocol.c ../core/link_protocol.c
	$(CC) $(CFLAGS) -o $@ $^

test_turbo: test_turbo.c ../core/turbo_sync.c ../core/link_protocol.c
	$(CC) $(CFLAGS) -o $@ $^

test_features: test_features.c ../linux/src/emulator.o ../linux/src/audio.o ../linux/src/hud.o ../core/link_protocol.o ../core/turbo_sync.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

test_linkboy_fixes: test_linkboy_fixes.c ../core/link_protocol.c ../core/turbo_sync.c
	$(CC) $(CFLAGS) -o $@ $^

test_companion_quetzal: test_companion_quetzal.c ../core/companion_quetzal.c
	$(CC) $(CFLAGS) -o $@ $^

test_real_rom: test_real_rom.c ../linux/src/emulator.o ../linux/src/audio.o ../linux/src/hud.o ../core/link_protocol.o ../core/turbo_sync.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

clean:
	rm -f test_protocol test_turbo test_features test_linkboy_fixes test_companion_quetzal test_real_rom

.PHONY: all clean
