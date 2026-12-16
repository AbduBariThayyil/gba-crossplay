CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -Iinclude -I../core $(shell sdl2-config --cflags)
LDFLAGS ?= -lmgba -lpng -lz $(shell sdl2-config --libs) -lSDL2_ttf -lpthread

SRCS = src/main.c src/browser.c src/emulator.c src/audio.c src/discovery.c src/hud.c src/config.c src/companion.c ../core/link_protocol.c ../core/turbo_sync.c ../core/companion_quetzal.c
OBJS = $(SRCS:.c=.o)
TARGET = gba-crossplay

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) -o $@ $^ $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

install: $(TARGET)
	mkdir -p $(HOME)/.local/bin
	ln -sf $(CURDIR)/$(TARGET) $(HOME)/.local/bin/$(TARGET)
	@echo "Installed $(TARGET) to $(HOME)/.local/bin/$(TARGET)"

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean install
