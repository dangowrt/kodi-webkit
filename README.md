# kodi-webkit

`kodi-webview`, a WPE WebKit client for Kodi's web views, such as HbbTV
applications and web apps. Kodi starts it as a Wayland client and drives
its pages over the web channel that Kodi's `kodi_bridge_v1` protocol
carries (`protocol/`, MIT, from Kodi). The messages of the channel are
those of Kodi's `xbmc/web/WebChannel.h`, and these besides:

- Kodi to the client: in the setup of `view.open`, `uplink`,
  `softwareVideoDecoding`, `contentFilters` (`[{name, list}]`) and
  `contentFilterLists` (`[name]`); `navigation.back`, `navigation.forward`,
  `navigation.reload` and `navigation.stop` (`view`); `filter.list` (`name`,
  `list`), `filter.remove` (`name`), `profile.clear` (`profile`) and
  `engine.layoutDirection` (`rightToLeft`).
- The client to Kodi: `navigation.url` (`view`, `url`), `navigation.title`
  (`view`, `title`), `navigation.progress` (`view`, `percent`),
  `navigation.state` (`view`, `canGoBack`, `canGoForward`), `navigation.error`
  (`view`, `code`, `message`), `view.favicon` (`view`, `width`, `height`,
  `stride`, `pixels`, premultiplied ARGB8888), `view.exit` (`view`),
  `media.state` (`view`, `video`, `audio`, `paused`), `input.textField`
  (`view`, `text`), `filter.prepared` (`name`, `prepared`), `filter.progress`
  (`name`, `stage`, `done`, `total`) and `profile.cleared` (`profile`).

The views of a storage profile share its network session; a view that
names no profile gets `default`, which keeps nothing across runs.

Build with `make` and `make install`; needs WPE WebKit 2.x, wayland-client
and GStreamer.

Where the Widevine CDM only loads with a library preloaded, as on musl with
gcompat's `libgcompat-ifunc.so.0`, name it in `WIDEVINE_PRELOAD` when building:
`kodi-webview` then passes it to the engine for the web process alone, as
`WPE_WIDEVINE_CDM_PRELOAD`, and drops it from the preloads its other children
inherit from Kodi.

The user scripts `kodi-webview` adds to every page are the files in
`scripts/`, installed in `SCRIPTDIR` (`/usr/share/kodi-webkit/scripts`).
Each view reads them when it is created, so an edited script takes effect
with the next web app started.

Content filters arrive in Adblock Plus filter syntax. `kodi-webview-filter`,
installed in `LIBEXECDIR`, converts a list to WebKit content blocker rules
and compiles them into the store under `$XDG_DATA_HOME/kodi-webview-filters`,
keyed by the converted rules, so that a list is compiled once and kept
across runs. It runs as a process of its own because a large list takes
hundreds of megabytes to compile. It reports how far it has converted a
list, and how far WebKit has compiled it where WebKit has the
`compile-progress` signal on `WebKitUserContentFilterStore`; `kodi-webview`
passes both on to Kodi for its progress dialog.

Licensed under the GPL-2.0-or-later (LICENSE).
