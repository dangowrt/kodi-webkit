PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner
PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
LIBDIR ?= $(PREFIX)/lib
LIBEXECDIR ?= $(PREFIX)/libexec
GSTPLUGINDIR ?= $(LIBDIR)/gstreamer-1.0
SCRIPTDIR ?= $(PREFIX)/share/kodi-webkit/scripts
CFLAGS ?= -O2
# library the web process preloads to load the Widevine CDM, if any
WIDEVINE_PRELOAD ?=

DEPS := wpe-webkit-2.0 wayland-client gstreamer-1.0
DEPS_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(DEPS))
DEPS_LIBS := $(shell $(PKG_CONFIG) --libs $(DEPS))

FILTER_DEPS := wpe-webkit-2.0
FILTER_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(FILTER_DEPS))
FILTER_LIBS := $(shell $(PKG_CONFIG) --libs $(FILTER_DEPS))

SINK_DEPS := gstreamer-1.0 gstreamer-audio-1.0
SINK_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(SINK_DEPS))
SINK_LIBS := $(shell $(PKG_CONFIG) --libs $(SINK_DEPS))

VSINK_DEPS := gstreamer-1.0 gstreamer-video-1.0 gstreamer-allocators-1.0
VSINK_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(VSINK_DEPS))
VSINK_LIBS := $(shell $(PKG_CONFIG) --libs $(VSINK_DEPS))

GENERATED := kodi-bridge-v1-client-protocol.h kodi-bridge-v1-protocol.c

all: kodi-webview kodi-webview-filter libgstkodiaudiosink.so libgstkodivideosink.so

kodi-webview: kodi-webview.o channel.o kodi-bridge-v1-protocol.o
	$(CC) $(CFLAGS) -o $@ kodi-webview.o channel.o kodi-bridge-v1-protocol.o $(LDFLAGS) $(DEPS_LIBS)

kodi-webview.o: kodi-webview.c channel.h protocol/kodi-web-audio.h protocol/kodi-web-video.h \
		$(GENERATED)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPS_CFLAGS) -I. \
		-DKW_FILTER_HELPER='"$(LIBEXECDIR)/kodi-webview-filter"' \
		-DKW_SCRIPT_DIR='"$(SCRIPTDIR)"' \
		$(if $(WIDEVINE_PRELOAD),-DKW_WIDEVINE_PRELOAD='"$(WIDEVINE_PRELOAD)"') \
		-c -o $@ kodi-webview.c

channel.o: channel.c channel.h $(GENERATED)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPS_CFLAGS) -I. -c -o $@ channel.c

kodi-bridge-v1-protocol.o: kodi-bridge-v1-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPS_CFLAGS) -I. -c -o $@ kodi-bridge-v1-protocol.c

kodi-webview-filter: kodi-webview-filter.o filter-convert.o
	$(CC) $(CFLAGS) -o $@ kodi-webview-filter.o filter-convert.o $(LDFLAGS) $(FILTER_LIBS)

kodi-webview-filter.o: kodi-webview-filter.c filter-convert.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FILTER_CFLAGS) -I. -c -o $@ kodi-webview-filter.c

filter-convert.o: filter-convert.c filter-convert.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FILTER_CFLAGS) -I. -c -o $@ filter-convert.c

libgstkodiaudiosink.so: kodiaudiosink.o
	$(CC) $(CFLAGS) -fPIC -shared -o $@ kodiaudiosink.o $(LDFLAGS) $(SINK_LIBS)

kodiaudiosink.o: kodiaudiosink.c protocol/kodi-web-audio.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC $(SINK_CFLAGS) -I. -c -o $@ kodiaudiosink.c

libgstkodivideosink.so: kodivideosink.o
	$(CC) $(CFLAGS) -fPIC -shared -o $@ kodivideosink.o $(LDFLAGS) $(VSINK_LIBS)

kodivideosink.o: kodivideosink.c protocol/kodi-web-video.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC $(VSINK_CFLAGS) -I. -c -o $@ kodivideosink.c

kodi-bridge-v1-client-protocol.h: protocol/kodi-bridge-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

kodi-bridge-v1-protocol.c: protocol/kodi-bridge-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

install: all
	install -D -m 0755 kodi-webview $(DESTDIR)$(BINDIR)/kodi-webview
	install -D -m 0755 kodi-webview-filter $(DESTDIR)$(LIBEXECDIR)/kodi-webview-filter
	install -D -m 0755 libgstkodiaudiosink.so $(DESTDIR)$(GSTPLUGINDIR)/libgstkodiaudiosink.so
	install -D -m 0755 libgstkodivideosink.so $(DESTDIR)$(GSTPLUGINDIR)/libgstkodivideosink.so
	install -d $(DESTDIR)$(SCRIPTDIR)
	install -m 0644 scripts/*.js $(DESTDIR)$(SCRIPTDIR)/

clean:
	rm -f kodi-webview kodi-webview-filter libgstkodiaudiosink.so libgstkodivideosink.so $(GENERATED) *.o

.PHONY: all install clean
