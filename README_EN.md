# PureFox

**Network audio endpoint on Luckfox Pico Max / Ultra with external clock support**

> This is a fork of [ppy2/PureFox_v2](https://github.com/ppy2/PureFox_v2) (`MAX_6.X` branch). It keeps only the NAA, Scream, APScream, APrender (UPnP), [MPD (UPnP)](#mpd-upnp), [Yandex Music](#yandex-music) and [Zvuk](#zvuk) players, makes the output bit-perfect and lets you choose the Linux kernel: 6.1 or 5.10. A [Tweaks](#tweaks-tab) tab of the web page sets the CPU frequency, I2S pin drive, DMA periods and where the playback buffer lives (DDR or on-chip SRAM, up to 504 KB). See [Changes in this fork](#changes-in-this-fork).


## About

PureFox is a firmware for **Luckfox Pico Max** and **Ultra** boards based on Rockchip RV1106, turning them into a high-quality network audio transport with support for:

#### Network Player Mode

- **I2S** output (external clocking EXT / internal PLL synthesizer)
- **USB** output (UAC2)

#### USB Transport Mode

- USB (UAC2) to I2S

#### Supported Audio Standards

- PCM 2ch up to 768 kHz or PCM 8ch up to 192 kHz
- Native DSD (64–512 over USB; up to DSD1024 in I2S mode with the 1024x MCLK multiplier, DSD512 with the old 1.6 driver)

## Changes in this fork

Compared with the upstream [ppy2/PureFox_v2](https://github.com/ppy2/PureFox_v2):

### Audio

- **Bit-perfect output.** The I2S driver no longer has a software volume control, so PCM reaches the DAC unaltered. Mute is kept (GPIO mute, auto-mute, the "PCM Playback Switch" control). The volume slider in the web interface and the rotary volume encoder support are removed.
- **DSD1024 over I2S** with the 1024x MCLK multiplier (45.1584 / 49.152 MHz). USB to I2S mode stays at DSD512.
- **DSD fast path** in the I2S driver: the DSD word swap is done in a cached buffer, so the uncached DMA buffer is written only once per sample.

### Linux kernel

Forum users reported that firmware 1.6 (kernel 5.10) sounds different from 2.8 (kernel 6.1). To let you compare, the firmware carries three kernel choices:

| Choice | Kernel | I2S driver | DSD over I2S | USB to I2S |
| ------ | ------ | ---------- | ------------ | ---------- |
| **6.1** (default) | 6.1.118 | this fork's | up to DSD1024 | yes |
| **5.10** | 5.10.160, the PureFox 1.x kernel and config | this fork's | up to DSD1024 | no |
| **5.10 (old drv)** | 5.10.160-pf16, the same kernel | PureFox 1.6's, with its device trees and clock setup | up to DSD512 | no |

- **6.1 and 5.10** run the same I2S driver (bit-perfect, the same I2S settings), so they differ only in the kernel and, by default, the CPU clock (below).
- **5.10 and 5.10 (old drv)** differ only in the I2S driver and device trees. The old driver has a software volume control; it stays at 100 and the web interface does not change it, and at 100 PCM passes unaltered.
- **Switching.** The "Kernel 6.1 | 5.10 | 5.10 (old drv)" selector on the **Tweaks** tab writes the selected kernel and the device tree of the current I2S mode to the boot partition, verifies them and reboots the board. Do not power off while it writes; if the write fails, retry it or reflash the board with RV1106_Toolkit. From the shell: `/opt/kernel.sh 6.1`, `/opt/kernel.sh 5.10` or `/opt/kernel.sh 1.6` (5.10 with the old driver), then `reboot`; `/opt/kernel.sh` with no argument shows the running and the selected kernel.
- **CPU clock.** With the default setting, 5.10 runs the CPU at 1296 MHz (performance governor) and 6.1 stays at the 1104 MHz the bootloader sets. 1296 MHz is the top: the CPU supply is fixed at 0.9 V, too low for 1416–1608 MHz. The **Tweaks** tab can set the same frequency for both.
- **With kernel 5.10** (either driver) the USB port is host only: output to a USB DAC works, USB to I2S mode does not.
- The online update keeps the kernel choice.

### Tweaks tab

The second tab of the web page. The kernel selector is there, with a line under the warning on what works with the selected kernel (DSD1024, USB to I2S), together with settings that do not change the audio data but make the board quieter electrically while it plays. They apply at once, are kept across reboots and online updates (`/etc/lownoise.conf`), and their defaults keep the board as it was. Compare them by ear, one at a time.

| Setting | Default | What it does |
| ------- | ------- | ------------ |
| **CPU frequency** | 1296 MHz on 5.10, 1104 MHz on 6.1 | Caps the CPU clock (408–1296 MHz): less current. Most playback takes little CPU, but DSD1024 over NAA takes most of it; check DSD512/1024 and 768 kHz for dropouts after lowering it. |
| **I2S pin drive** | level 2 | Drive strength 0–7 of the SCLK, LRCK and data outputs. Lower: slower edges, less ringing and ground bounce, but below level 3 clock jitter rises; higher helps with long wires. |
| **MCLK pin drive** | level 3 | The same for the MCLK output. Below level 3 jitter rises (about +20% at level 1, +50–80% at level 0); levels 3–7 measure the same. No effect in EXT mode, where MCLK is an input. |
| **DMA periods per buffer** | 16 | The driver splits the ALSA buffer into at least 16 periods, one interrupt each. 8, 4 or 2 give fewer, longer periods. Applies when playback starts. With DSD1024 over NAA keep 16: with fewer periods the buffer gets as short as 3 ms, and playback stutters and then stops. |
| **Playback buffer** | DDR | Where the I2S DMA reads the audio from. DDR: the 1 MB buffer in RAM, shared with Linux, the players and the network. SRAM: 248 KB of on-chip memory (the unused ISP's), off the DDR bus. The buffer is then at most 248 KB: about 22 ms at DSD1024, 44 ms at DSD512, 40 ms at 768 kHz. SRAM 2× adds the unused NPU's 256 KB memory: 504 KB, about 45 ms at DSD1024 and 84 ms at 768 kHz; the NPU bus clocks run while playing. Applies when playback starts. If high rates click or drop out, go back to DDR. Kernels 6.1 and 5.10. |
| **Scream resampling** | On | Off: ALSA does not resample a rate the I2S output does not take; Scream fails instead. |

From the shell: `/opt/lownoise.sh set KEY VALUE`, see the script for the keys.

### Players

- **Only NAA (HQPlayer), Scream, APScream, APrender (UPnP) and MPD (UPnP) remain.** Roon Ready, Squeezelite, AirPlay (shairport-sync), APlayer, Spotify Connect, Qobuz Connect, Tidal Connect and CelMusper are removed, together with the libraries only they used. The root filesystem image shrank from about 39 MB to 26 MB (about 36 MB with the three kernels of the [kernel choice](#linux-kernel); MPD (UPnP) and Yandex Music add about 3 MB).
- **Scream next to APScream.** Besides the closed-source APScream receiver there is the open-source [Scream](https://github.com/duncanthrax/scream) 3.6 receiver (ALSA output). It needs the standard Scream driver on Windows; it does not take APScream's ASIO sender in AP or TCP mode. The settings page sets the mode (multicast/unicast), multicast group, port, network interface, latency and ALSA device. Scream may let ALSA resample a rate the I2S output does not take; the **Scream resampling** switch on the [Tweaks](#tweaks-tab) tab turns that off.
- **APScream** is the latest (2.9) [Album Player](https://albumplayer.ru) receiver for the asioscream ASIO driver (native DSD, UDP or TCP, port 4011). Its settings page sets every `config.txt` parameter: AP, TCP and MMAP modes, port, ALSA buffer, preload, latency, CPU core and process priority. By default the ALSA buffer is 16384 frames and the preload 20000, so playback starts in about half a second at 44.1 kHz; the receiver's own 100000 took about 2 s. The preload must stay above the buffer (the driver rounds it up to a whole number of periods, 16384 becomes 16400), otherwise APScream plays nothing.
- **NAA**: newer `networkaudiod`; the name shown in HQPlayer is unique per board (hostname plus the last six hex digits of the MAC address).
- **MPD (UPnP)** is back as in upstream, MPD with the upmpdcli renderer, with bit-perfect output, see [below](#mpd-upnp).
- **Yandex Music** (ported from [DigiFox](https://github.com/DrModd/DigiFox)) has its own player, without MPD, see [below](#yandex-music).
- **Zvuk** (zvuk.com): a separate player with the same player code inside as Yandex Music and the same desktop app, see [below](#zvuk).
- **The selected player survives a power cut**: the choice is written to flash as soon as it is made.

### Firmware and updates

- **Releases on GitHub.** Firmware builds are published as [GitHub releases](https://github.com/fkrutko/PureFox_v2/releases) of this repository, numbered `2.8.<commit count>` (e.g. 2.8.166).
- **Online update from GitHub.** The version button in the web interface downloads the latest release over HTTPS with certificate verification (curl), checks its SHA-256 checksums and installs it over the running system, keeping user settings (output, I2S settings, Scream settings, password, …). The selected kernel is flashed, and only when it changed; the kernel choice is kept. The update no longer pulls files from luckfox.puredsd.ru.
- **Back to ppy.** The **Back to ppy** button at the bottom of the [Tweaks](#tweaks-tab) tab replaces this firmware with the latest upstream build of ppy2, the way its own online update does (`/opt/to_ppy.sh`: rsync from luckfox.puredsd.ru, then the boot partitions are flashed), and reboots. Settings return to upstream defaults; the selected player is kept (Scream becomes APScream). To come back to this fork, see [Installation from the console](#installation-from-the-console).

### Building

- `./release.sh` builds the current commit locally and publishes it as the latest GitHub release (`gh` required). `./build.sh` only builds.
- Three kernels are built: 6.1 (the main one, in `boot.img`) and two 5.10 variants (packages `linux510` and `linux510-pf16`); their zImage and device trees go to `/data/boot/<choice>/`.
- Builds on hosts with GCC 15 (e.g. Fedora 43); Buildroot uses ccache.

## Specifications

| Parameter          | Value                     |
| ------------------ | ------------------------- |
| Processor          | Rockchip RV1106           |
| Linux Kernel       | 6.1 or 5.10 (selectable)  |
| Power Consumption  | 80–120 mA                |
| Storage            | SPI NOR Flash or eMMC     |
| Power Supply       | 5V via USB Type-C         |
| Outputs            | I2S (EXT/PLL), USB (UAC2) |

## Firmware

### Download

The latest firmware of this fork is on the [Releases page](https://github.com/fkrutko/PureFox_v2/releases/latest): `PureFox-<version>.zip` is the image for flashing over USB.

Upstream firmware (with all players): [MEGA](https://mega.nz/folder/jhJzXZKJ#Y6YbHsS9xCfJL4TKOVeQ4Q), [Yandex.Disk](https://disk.yandex.ru/d/g8tOCR7uFATj5Q).

### Installation (via USB)

1. Install drivers from [Luckfox Wiki](https://wiki.luckfox.com/Luckfox-Pico-RV1106/Downloads)
2. Run [RV1106_Toolkit.exe](https://mega.nz/file/ndFiCATS#CG5lF0Nz7JWhmoyrECxeIQDIw3iS5Lv3PZq-MIzJa9c) as Administrator, select **rv1106**
3. Hold the **BOOT** button on the board and connect USB
4. Wait for **Maskrom** to appear in the program
5. Unzip the firmware, then select Download → USB → Search Path → firmware folder
6. Check all files and click **Download**
7. After **Download done**, wait 1 minute, then disconnect the board

### Installation from the console

A board running ppy2 or an older build of this fork can be upgraded over the network, without USB. Log in to the board over SSH (`root` / `purefox`) and run:

```
wget -O /opt/update.sh https://raw.githubusercontent.com/fkrutko/PureFox_v2/MAX_6.X/ext_tree/board/luckfox/rootfs_overlay/opt/update.sh && chmod 755 /opt/update.sh && /opt/update.sh
```

This replaces `/opt/update.sh` with this fork's online update script and runs it: the script downloads the latest release from GitHub, checks its checksums, installs it over the system and reboots the board. The selected player, the output and the password are kept. ppy2 has no curl, so this first download does not verify the server certificate; later updates use curl with verification. U-Boot stays the one from the previous firmware, which works.

Do not copy `update.sh` from Windows: Windows line endings make the shell report it as not found.

### Web Interface

Once booted, the device is available at `http://purefox/` or by IP. If the home DNS does not resolve short names, use the mDNS address `http://purefox.local/`.
The web interface supports automatic language switching (English, Russian, Chinese, German, French).  
Unused player buttons can be hidden by swiping left.  
The version button at the bottom installs the latest release from GitHub (online update).  
The **Tweaks** tab has the kernel selector (the board reboots) and the [low noise settings](#tweaks-tab).

SSH access is enabled: login `root`, password: `purefox`.

## Operating Modes

### I2S

- **EXT** — external master clock
- **PLL** — RV1106 frequency synthesizer. The quality of the internal PLL is surprisingly high. According to numerous subjective tests by audio experts, the internal PLL sound quality rivals that of expensive external clock generators.

<img title="" src="images/2026-05-24-10-02-10-image.png" alt="" width="389">

The I2S menu settings are configured in the web interface (the "I2S Settings" page) and let you adapt the I2S output to your DAC:

- **Mode** — `PLL` / `EXT`:
  - `PLL` — clocked by the internal RV1106 synthesizer (MCLK acts as **OUTPUT**).
  - `EXT` — external master clock (MCLK acts as **INPUT**).
- **Output Mode** — `STD` / `8CH` / `L/R` / `±L/±R`:
  - `STD` — standard 2-channel output.
  - `8CH` — 8-channel mode (PCM up to 192 kHz).
  - `L/R` — dual-mono mode.
  - `±L/±R` — dual-mono with balanced output.
- **MCLK** — `512` / `1024` (master clock multiplication factor).
- **PCM Swap** — `OFF` / `ON` — invert channel order for PCM.
- **DSD Swap** — `OFF` / `ON` — invert physical channels for DSD.
- **44/48 Swap** — `OFF` / `ON` — reverse frequency domain order (44.1 / 48 kHz).
- **Clocks in pause** — `OFF` / `ON` (default `OFF`) — with `ON`, BCLK/LRCK keep running with silence when PCM playback pauses or stops and between tracks, so the DAC stays locked and the start of the next track is not lost while it locks again. A change of rate or sample width still reprograms the bus briefly; DSD always stops it. Turn it off if the DAC behaves worse with it (for example does not go to standby). Applies at once, without a reboot, on all kernels (6.1, 5.10 and 1.6). Yandex Music does not stop the stream when the sample width changes: 16 and 24 bit go in one 32-bit stream.
- **48k → 44.1k** — `OFF` / `ON` (default `OFF`) — for boards with only the 44.1 kHz oscillator, where a 48 kHz track plays 8 % slow and flat. With `ON`, tracks of the 48 kHz family (48, 96, 192 kHz) go through the soxr resampler (very high, linear phase) to the same multiple of 44.1 kHz: 48 → 44.1, 96 → 88.2, 192 → 176.4 kHz. 44.1 kHz tracks and DSD stay bit-perfect. Applies to Yandex Music and Zvuk (from the next track) and MPD (UPnP, restarted automatically); other inputs (USB, AirPlay, NAA, Scream) are unchanged.

> **Warning:** the MCLK output has different settings in PLL and EXT modes (OUTPUT/INPUT), and any change to the I2S settings takes effect only after a **device reboot**.


### USB (UAC2 Gadget)

- PureCore UAC2 — USB Audio Class 2 emulation
- PCM 2ch up to 768 kHz
- DSD support (DoP and Native via Alt-Setting 2)
- **USB to I2S** mode — USB input → I2S output (kernel 6.1 only)
- Proprietary drivers required for Native DSD and ASIO. Available for testing upon request. Custom ASIO drivers are in development.

### Output Switching

Via web interface: **I2S ↔ USB** toggle

## Supported Players

- NAA (HQPlayer)
- Scream (Windows network sound card)
- APScream (ASIO, native DSD)
- APrender (Album Player UPnP renderer, settings on port 7779)
- MPD (UPnP): MPD with the upmpdcli renderer (UPnP AV and OpenHome)
- Yandex Music
- Zvuk

### MPD (UPnP)

As in upstream: [upmpdcli](https://www.lesbonscomptes.com/upmpdcli/) is the UPnP AV and OpenHome renderer that control points (BubbleUPnP, mconnect, Linn Kazoo, JPLAY…) see, and MPD plays what it queues.

- **Name** in the control point: hostname plus the last six hex digits of the MAC address, like the NAA name.
- **Formats:** FLAC, WAV/AIFF, DSF/DFF (native DSD where the output takes it), MP3, AAC, Ogg Vorbis, WavPack, over HTTP.
- **Bit-perfect:** ALSA output to the output selected in `/etc/asound.conf`, no mixer (volume in the control point does nothing), no ReplayGain, no resampling or format conversion (`/etc/mpd.conf`).
- MPD listens only on 127.0.0.1:6600 for upmpdcli; there is no music database.

### Yandex Music

Ported from [DigiFox](https://github.com/DrModd/DigiFox), which based it on the Volumio plugin [achechulin/volumio-plugins-sources](https://github.com/achechulin/volumio-plugins-sources/tree/master/yandex_music). No Node.js and no web page: a small C service talks to Yandex and is controlled over the network by an app on your computer.

- **The Yandex Music button** in the player list makes it the player. Starting a track from the app does the same when another player is active.
- **`ymusicd`** (C, libcurl + OpenSSL + libFLAC + libmad + alsa-lib, `ext_tree/package/ymusic`, service `S96ymusicd`, always running) listens on port 6601 for the app (JSON API, see below) and plays the queue itself:
  - the track link comes from `get-file-info` (HMAC-SHA256 signature); the `encraw` file is decrypted on the fly (AES-128-CTR) into a 4 MB window in memory, a seek far from it is a new request from that place, and a dropped CDN connection resumes where it stopped;
  - FLAC is decoded by libFLAC, MP3 by libmad at 24 bits with the LAME encoder delay and padding trimmed, as in MPD;
  - output to ALSA `default` (the output selected in `/etc/asound.conf`) unchanged: no volume, no resampling, samples only zero-padded to a wider container when the DAC needs it; the next track in the same format follows without a gap, and the start of the next and previous tracks is fetched in advance, so skipping is quick;
  - the ALSA stream never stops while it plays: on pause, seek or skip the unplayed part of the ALSA buffer is taken back (`snd_pcm_rewind`) and silence fills the wait, so the I2S clocks keep running and the DAC does not mute for a second or two to lock again; resume continues from the same sample;
  - it plays only while Yandex Music is the selected player (`/etc/rc.pure/S95ymusic` creates `/tmp/ymusic/active`); choosing another player makes it close ALSA first;
  - Every track goes into the Yandex listening history (`/plays` at its start and end).
  - My Wave: like the desktop app, `trackStarted` when a track starts; `trackFinished` or `skip` with the time listened go with the next batch request (or all at once when you leave the wave). Skipping forward (or fewer than 3 tracks left in the queue) fetches a fresh batch that replaces the wave tracks not played yet.
- **Login:** open the `oauth` link from `/status` in a browser, log in, and send the address of the page you land on (with `access_token=…`) to `POST /login`. Your password never reaches the board; the token is kept in `/var/lib/ymusic/token` and survives the online update.
- **Quality:** Lossless FLAC (when the track has it, otherwise MP3 320), MP3 320 or normal MP3 (`/var/lib/ymusic/quality`). Needs a Yandex Plus subscription.
- Error log: `/tmp/ymusicd.log`. Verbose log: `/etc/init.d/S96ymusicd stop; ymusicd -v`.

#### Yandex Music API

`http://<board>:6601/…`. Parameters go in the query string or in a POST form body (`application/x-www-form-urlencoded`). Every answer is JSON with `"ok": true`; on an error `"ok": false` and `"msg"` (in Russian) with an HTTP 4xx/5xx code. Covers are `https://` links at 400×400, durations are in seconds. `GET /` lists the endpoints. There is no authentication, like the rest of the board's network services.

| Request | What it does |
|---|---|
| `GET /status` | version, `token`, `login`, `plus`, `quality`, `oauth` (login link) |
| `POST /login` `token=` | log in with the `access_token` or the whole address after login |
| `POST /logout` | delete the token |
| `POST /quality` `q=lossless\|hq\|nq` | quality of the next tracks |
| `GET /home` | `playlists` (own), `personal` (For you), `stations` (`seed`, `name`, `cover`, `color`) |
| `GET /likes` | liked tracks |
| `GET /search?q=` | `tracks`, `albums`, `artists`, `playlists` |
| `GET /album?id=` · `/artist?id=` · `/playlist?uid=&kind=` | details with `tracks`; album and artist also have a `seed` for `/wave` |
| `POST /queue` `ids=id:album,…&start=N` | replace the queue and play from track N; `append=1` adds to the end |
| `POST /wave` `seed=` | My Wave (`user:onyourwave`, the default), a station, `album:<id>` or `artist:<id>` |
| `GET /queue?before=5&after=10` | `prev`, `current`, `next` around the current track (up to 100 each way) |
| `GET /now` | the current track: `state`, `title`, `artist`, `album`, `id`, `a`, `cover`, `pos`, `dur`, `song`, `n`, `wave`, `codec`, `audio`, `kbps`, `svc` (active player, `ymusic` when it is Yandex Music) |
| `/next` `/prev` `/toggle` `/pause` `/stop` `/play?pos=N` | playback (GET or POST); `play` without `pos` resumes |
| `/seek?t=95` · `/seek?d=-10` | seek: `t` is seconds from the start of the track, `d` is relative to the current position (`d=30` forward, `d=-10` back); fractions allowed; `pos` and `dur` in `/now` use the same seconds |
| `POST /like` · `/dislike` `id=&a=` | like; dislike also skips the track |

A track is `{"id","a"(album),"title","artist","album","cover","dur","ok"}`; `ok: false` means it can't be played, and `/queue` skips it.

```sh
curl http://192.168.1.43:6601/now
curl -d seed=user:onyourwave http://192.168.1.43:6601/wave
curl http://192.168.1.43:6601/next
```

### Zvuk

[Zvuk](https://zvuk.com) (formerly SberZvuk) is a separate player, like NAA or APScream: its service runs only while Zvuk is selected on the main page, and the same desktop app as for Yandex Music controls it.

- **The Zvuk button** in the player list starts `zvukd` (`/etc/rc.pure/S95zvuk`, restarted 2 s after a crash); choosing another player stops it.
- **`zvukd`** (C, `ext_tree/package/zvuk`) listens on port 6602 and plays the queue with the same player as `ymusicd` (shared code: `ext_tree/package/stream-core/player.c`): the same unchanged output to ALSA, no gaps in the I2S stream, prefetch of the neighbouring tracks and soxr 48 → 44.1 kHz with `RESAMPLE_48=1`.
- It talks to Zvuk through the GraphQL `zvuk.com/api/v1/graphql` and `zvuk.com/api/tiny` APIs (as the [zvuk-music](https://github.com/trudenboy/zvuk-music) library and the [Music Assistant provider](https://github.com/trudenboy/ma-provider-zvuk-music) do), with browser headers: otherwise the bot protection answers HTTP 418.
- **Login:** log in at [zvuk.com](https://zvuk.com) in a browser, open [zvuk.com/api/tiny/profile](https://zvuk.com/api/tiny/profile) (the `oauth` link from `/status`) and send the `token` value or the whole page to `POST /login`. Without a login that page holds an anonymous token, which the service refuses. The token is kept in `/var/lib/zvuk/token` and survives the online update.
- **Quality:** `lossless` — FLAC (in an MP4 container, no DRM; MP3 320 when the track has none), `hq` — MP3 320, `nq` — MP3 128 (`/var/lib/zvuk/quality`). FLAC and MP3 320 need a subscription.
- **Wave:** `POST /wave` without `seed` plays Zvuk's personal wave (`personalWaveContent`); `seed=album:<id>` / `artist:<id>` / `track:<id>` / `playlist:<id>` plays Zvuk's radio for it (`recommenderRadio`; queries as in [zvuk-swift](https://github.com/korenskoy/zvuk-swift)). Zvuk takes no track feedback: when fewer than 3 wave tracks are left after the current one, the service appends a new batch without repeats. This API has no play history. The personal playlists are `personal` in `/home`.
- Error log: `/tmp/zvukd.log`. Verbose log: `/etc/rc.pure/S95zvuk stop; zvukd -v`.

#### Zvuk API

`http://<board>:6602/…` — the same endpoints and replies as the [Yandex Music API](#yandex-music-api), except:

| Request | Difference |
|---|---|
| `GET /status` | `service: "zvuk"`; no `plus`; `oauth` is the page with the token |
| `POST /login` `token=` | the token or the whole `zvuk.com/api/tiny/profile` page |
| `GET /home` | `stations` is empty |
| `GET /album?id=` · `/artist?id=` | `seed` is Zvuk's radio for the album / artist |
| `GET /playlist?kind=` | `kind` is the playlist id (`uid` is not needed) |
| `POST /queue` `ids=id,…` | track ids; an `:album` suffix is accepted and ignored |
| `POST /wave` `seed=` | `user:onyourwave` (default) — personal wave; `album:`, `artist:`, `track:`, `playlist:<id>` — radio; no stations |
| `POST /like` · `/dislike` `id=` | like adds to the collection; dislike hides the track and skips it |
| `POST /output` | none: the process is simply stopped |

## Repository Branches

| Branch       | Platform                  |
| ------------ | ------------------------- |
| `MAX_6.X`    | Luckfox Pico Max          |
| `ULTRA_6.X`  | Luckfox Pico Ultra (eMMC) |

## Pinout (LuckFox Pico MAX example)

![image](https://forum.puredsd.ru/uploads/default/optimized/2X/c/c4b521acfee5bceaba972793da2c3ec7d33bbdbd_2_533x500.jpeg)

BBB — corresponds to BeagleBone Black pins from the related project [Pure_v2](https://github.com/ppy2/Pure_v2)

## Contacts

- Forum: [PureDSD](https://forum.puredsd.ru/t/luckfox-pico-max-ultra-endpoint-s-vneshnimi-klokami-na-rockchip-rv1106/1172)
