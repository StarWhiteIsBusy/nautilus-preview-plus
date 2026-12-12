CC ?= gcc
PKGS = gtk4 libadwaita-1 poppler-glib libnautilus-extension-4 libavformat libavcodec libavutil libswscale libswresample libpulse-simple
CFLAGS += -O2 -Wall -Wextra -fPIC -Isrc $(shell pkg-config --cflags $(PKGS))
LDFLAGS += -shared $(shell pkg-config --libs $(PKGS)) -lmd4c -lm

TARGET = libnautilus-quickview.so
SRCS = src/nautilus-quickview-ext.c src/qv-media.c src/qv-mpris.c

all: $(TARGET)

$(TARGET): $(SRCS) src/qv-media.h src/qv-mpris.h
	$(CC) $(CFLAGS) $(SRCS) -o $@ $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
