# kodi-webkit

`kodi-webview`, a WPE WebKit client for Kodi's web views, such as HbbTV
applications and web apps. It implements the engine side of Kodi's
engine contract, which Kodi's web view design document describes; this
file lists what the client does on each part of it.

## The engine contract, from the client's side

- **Start.** Kodi starts `kodi-webview` without arguments, with two
  connections, and names their descriptors in `WAYLAND_SOCKET` and
  `KODI_WEB_CHANNEL`. The client refuses to start where either names no
  open descriptor, and closes every other descriptor it inherits. The
  data, configuration, state and cache directories come as the XDG base
  directories, the audio and video sockets as `KODI_WEB_AUDIO_SOCKET` and
  `KODI_WEB_VIDEO_SOCKET`, Kodi's Widevine CDM as `KODI_WEB_CDM_DIR`.
- **Wayland.** On the first connection it is a Wayland client of Kodi's
  compositor; Kodi's `kodi_bridge_v1` protocol (`protocol/`, MIT, from
  Kodi) binds each view to its surface (`create_view`).
- **Channel.** On the second connection Kodi drives the views over the
  web channel (`channel.h`). Each message is one frame of unsigned 32-bit
  little-endian integers and bytes: the envelope's length, the number of
  bodies, each body's length, the JSON envelope, then the bodies. The
  client grows its buffer only as bytes arrive, and ends the connection
  on a frame it cannot take.
- **Ready.** The client reports its abilities (`engine.abilities`), then
  `engine.ready`; Kodi sends nothing before that.
- **Views.** For `view.open` the client binds a surface with
  `create_view`, reports `view.created` and the view's video identifier
  (`view.video`), and applies the view's setup before the first load,
  among it whether the view is offered encrypted media (`encryptedMedia`,
  absent taken as true). It reports `view.closed` once the binding is
  destroyed.
- **Messages.** The messages of the channel are those of Kodi's
  `xbmc/web/WebChannel.h`, and these besides:

  - Kodi to the client: `navigation.back`, `navigation.forward`,
    `navigation.reload` and `navigation.stop` (`view`); `profile.clear`
    (`profile`) and `engine.layoutDirection` (`rightToLeft`).
  - The client to Kodi: `navigation.url` (`view`, `url`),
    `navigation.title` (`view`, `title`), `navigation.state` (`view`,
    `canGoBack`, `canGoForward`), `view.exit` (`view`), `view.video`
    (`view`, `videoId`), `media.state` (`view`, `video`, `audio`,
    `paused`), `filter.progress` (`name`, `stage`, `done`, `total`) and
    `profile.cleared` (`profile`).

  The client keeps every field it sends within the bound Kodi sets for it
  in `xbmc/web/WebInputLimits.h` (`bounds.h`), and answers a request that
  a page supplies past a bound itself, as Kodi would.
- **Sockets.** `kodiaudiosink` plays a page's audio through Kodi's
  audio socket (`kodi-web-audio`), `kodivideosink` hands its decoded
  frames to Kodi's video socket (`kodi-web-video`, version 2), whose
  HELLO names the page's video identifier, WebKit's page identifier in
  decimal. The headers are in `protocol/`, from Kodi.
- **Stop.** The program exits with status 0 when Kodi stops it
  (`SIGTERM`) and with a failure status when it cannot start or loses
  Kodi: a connection that ends, or the bridge removed. Kodi logs the
  status and acts the same for every value.

The views of a storage profile share its network session; a view that
names no profile gets `default`, which keeps nothing across runs.

## Building and installing

WPE WebKit comes first, so that `pkg-config` finds `wpe-webkit-2.0`. Where
the system has no WPE WebKit built with the options below, build and
install the `kodi-web-views` branch of <https://github.com/dangowrt/WebKit>
with the `cmake` command of section 2 of Kodi's Linux notes
(<https://github.com/dangowrt/xbmc/blob/kodi-web-views/docs/web-views/README.Linux.md#2-build>):

```
git clone --depth 1 -b kodi-web-views https://github.com/dangowrt/WebKit.git
cmake -S WebKit -B build-webkit -G Ninja -DPORT=WPE ...
cmake --build build-webkit
cmake --install build-webkit
```

Then build and install `kodi-webview` from the `kodi-web-views` branch:

```
git clone -b kodi-web-views https://github.com/dangowrt/kodi-webkit.git
make -C kodi-webkit
make -C kodi-webkit install
```

Building needs a C compiler, `make`, `pkg-config` and `wayland-scanner`,
and the development files of:

- WPE WebKit 2.x (`wpe-webkit-2.0`), built with the WPE Platform API for
  Wayland (`-DENABLE_WPE_PLATFORM=ON -DENABLE_WPE_PLATFORM_WAYLAND=ON`) and
  with video;
- `wayland-client`;
- libxkbcommon 1.13.0 or newer, whose headers WPE WebKit's include, and
  the kernel's `linux/input-event-codes.h`;
- GStreamer 1.x: `gstreamer-1.0`, `gstreamer-audio-1.0`,
  `gstreamer-video-1.0` and `gstreamer-allocators-1.0`.

`make install` installs `kodi-webview` as Kodi's web engine add-on
`webengine.wpewebkit`: its `addon.xml` in
`KODI_DATADIR/addons/webengine.wpewebkit/` (`KODI_DATADIR` defaults to
`PREFIX/share/kodi`) and `kodi-webview` itself in
`KODI_LIBDIR/addons/webengine.wpewebkit/` (`KODI_LIBDIR` defaults to
`LIBDIR/kodi`), where Kodi finds a binary add-on. It puts
`kodi-webview-filter` in `LIBEXECDIR`, the GStreamer sinks `kodiaudiosink`
and `kodivideosink` in `GSTPLUGINDIR` and the user scripts in `SCRIPTDIR`.
Kodi offers to enable the add-on at its first start after the install; it
can also be enabled under Add-ons. The setting "Web engine" chooses it
where several engines are enabled.

At run time WPE WebKit's sandbox and network need bubblewrap,
xdg-dbus-proxy and a GIO TLS module (glib-networking), and page media needs
GStreamer's base plugins, gst-libav and the decoders of the platform, such
as `v4l2codecs`. The list OpenWrt's package depends on is in section 3 of
Kodi's Linux notes
(<https://github.com/dangowrt/xbmc/blob/kodi-web-views/docs/web-views/README.Linux.md>).

WPE WebKit's sandbox makes `/var/run` and `/var/tmp` links to its own `/run`
and `/tmp`, so `XDG_RUNTIME_DIR` lies outside those two paths, as does Kodi's
temp directory where `XDG_RUNTIME_DIR` is unset. Where a session bus is
present, xdg-dbus-proxy may print "Error writing credentials to socket:
Broken pipe" when a page starts: a D-Bus peer closed its connection, and the
page loads as usual.

## WPE WebKit, released or patched

`kodi-webview` runs on WPE WebKit as released and on WPE WebKit with the
patches of the wpewebkit package of OpenWrt's video feed
(<https://github.com/openwrt/video>, `libs/wpewebkit`). The `kodi-web-views`
branch of <https://github.com/dangowrt/WebKit> is release 2.54.3 with one
commit for each of those patches; section 2 of Kodi's Linux notes gives the
CMake options the package uses. One build of `kodi-webview` runs on either:
it looks for the engine's patched features at run time and goes on without
those it does not find. With WPE WebKit as released:

- the engine draws a page's video itself with GL, inside the page, and none
  goes to Kodi's video plane, which costs performance;
- the engine has no Widevine CDM from Kodi (the external CDM backend,
  `-DENABLE_EXTERNAL_CDM=ON`);
- HTTP resources are cached on disk also where `KODI_WEBVIEW_DISK_CACHE=0`
  asks for memory only;
- `kodi-webview-filter` compiles filter lists without progress reports;
- the fixes of the patch set are missing, among them those for
  text-input-v3, the remote's OK, Select and digit keys, the HbbTV XHTML
  type, YUV colour and range, looping and live media, and RISC-V,
  PowerPC, x87 and musl builds.

The GStreamer sinks work with either engine. Without `kodiaudiosink`, or
where Kodi offers no audio socket, GStreamer plays a page's audio on the
system's audio device; without `kodivideosink`, or where Kodi offers no
video socket, the engine draws the video with GL. `kodivideosink` names its
page to Kodi when it connects and `kodi-webview` reports each view's
identifier (`view.video`), so Kodi tells the views' video apart. A page's
media whose view Kodi cannot identify is shown without Kodi's video layer.

Where the Widevine CDM only loads with a library preloaded, as on musl with
gcompat's `libgcompat-ifunc.so.0`, name it in `WIDEVINE_PRELOAD` when building:
`kodi-webview` then passes it to the engine for the web process alone, as
`WPE_WIDEVINE_CDM_PRELOAD`, and drops it from the preloads its other children
inherit from Kodi.

The user scripts `kodi-webview` adds to every page are the files in
`scripts/`, installed in `SCRIPTDIR` (`/usr/share/kodi-webkit/scripts`).
Each view reads them when it is created, so an edited script takes effect
with the next web app started.

Content filters arrive as WebKit content blocker rules, which Kodi converts
from Adblock Plus filter lists. `kodi-webview-filter`, installed in
`LIBEXECDIR`, compiles them into the store under
`$XDG_DATA_HOME/kodi-webview-filters`, keyed by the rules, so that a list is
compiled once and kept across runs. It runs as a process of its own because
a large list takes hundreds of megabytes to compile. It reports how far
WebKit has compiled a list where WebKit has the `compile-progress` signal on
`WebKitUserContentFilterStore`; `kodi-webview` passes that on to Kodi for its
progress dialog.

Licensed under the GPL-2.0-or-later (LICENSE).
