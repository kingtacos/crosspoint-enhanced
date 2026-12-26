# CrossPoint Enhanced (Xteink X4)

A heavily tuned custom fork of [CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader) for the **Xteink X4** E-Ink e-reader (ESP32-C3, 320 KB RAM, 4.26" SSD1677 display).

This build focuses on making a tiny, low-power E-Ink reader feel **twice as fast**, render **dramatically sharper illustrations and covers**, and **find & download books directly over Wi-Fi** without needing a computer or companion server.

---

## Feature Highlights

### 1. Standalone Open Library Browser & Direct EPUB Downloads (No PC Required)
Search and download books directly on your e-reader over Wi-Fi:
- **Search & curated shelves:** Browse Trending Today, Trending This Week, Fiction, Sci-Fi & Fantasy, Non-fiction, History, and Mystery & Thriller, plus saved recent searches and "More by Author".
- **English-edition smart matching:** Automatically filters for English editions and swaps non-Latin work titles (for example, displaying *Strange Pictures* instead of `□□□` tofu boxes for translated Japanese titles) so both browsing and downloads work cleanly.
- **Fast local library detection:** Instantly badges books already on your SD card and opens them directly.
- **Direct streaming downloads:** Built-in mirror discovery, automatic mirror failover, subtitle fallback, and live download progress straight to your SD card.

### 2. Faster Wi-Fi & Book Downloads
ESP32-C3 defaults throttle Wi-Fi throughput to save RAM. This build tunes the networking stack for much faster browsing and EPUB downloads without running out of memory:
- **Tuned Wi-Fi & TCP stack:** Raised the TCP receive window to **24 KB**, doubled Wi-Fi receive buffers (`4/12 → 8/24`), increased Wi-Fi packet aggregation (`BA_WIN=16`), enabled `TCP_NODELAY`, and removed an artificial **2 ms per-read stall** in the HTTP client.
- **Streaming gzip & keep-alive:** Open Library searches and shelves use HTTP keep-alive and **on-the-fly streaming gzip decompression**, cutting payload sizes and avoiding repeated handshakes.
- **32 KB buffered SD writes:** Downloaded EPUBs write to the SD card in large **32 KB** chunks instead of tiny per-packet writes, keeping downloads smooth alongside a live progress bar.

### 3. 2× Faster E-Ink UI (`207 ms` Custom Waveform)
The X4's factory fast-refresh waveform is locked to **416 ms** at all temperatures. This build introduces a custom-tuned UI waveform and non-blocking display pipeline:
- **Half the screen refresh time:** Menus, library lists, keyboard typing, and settings refresh in **207 ms** instead of **416 ms**, while book reading stays on the untouched factory waveform + 4-level grayscale for maximum contrast.
- **Snappy controls & partial repaints:** Non-blocking refreshes, deterministic 4–5 ms button debounce, faster key repeat (**~4.5 Hz** vs 2 Hz), and dirty-only 2-row menu updates cut software + SPI overhead down to **8–17 ms**.
- **Built-in UI Waveform Lab:** Tune refresh speed, voltage, frame count, and VCOM live on the device under **Settings → Display → UI Waveform Lab**, complete with a ghosting test and live millisecond timer.

### 4. Full-Resolution Image & Progressive JPEG Pipeline
Fixes the two biggest E-Ink image headaches — blurry progressive JPEGs and noisy, muddy downscaling — across **every** image type on the device:
- **Full-resolution Progressive JPEGs:** Standard embedded decoders drop progressive JPEGs (common in illustrated novels and manga) to 1/8th resolution. A custom streaming luma-only decoder decodes them at **full native resolution** inside ~19–39 KB of RAM — matching `libjpeg` bit-for-bit (`MAE = 0.000`) on tested book illustrations.
- **Unified crisp rendering everywhere:** In-book JPEGs/PNGs/GIFs, sleep-screen book covers, home-screen thumbnails, and custom wallpapers all share the same pipeline: exact fractional area-averaging downscale, subtle edge sharpening, background de-speckling (clean white paper, crisp black ink), and serpentine Sierra-2-4A dithering (plus 16×16 blue noise in 1-bit mode).
- **16× fewer SD writes & 6–8× faster processing:** Eliminated SD cache thrashing during first-time image decode and rewrote the hot resampling/dithering loop in pure 32-bit integer math.

### 5. Faster Page Turns, Typography & Reader Polish
- **No more 2-second stalls after illustrations:** Flipping from an illustrated page back to text drops from **~2.0 seconds** to **~645 ms** (**3.2× faster**), while image pages automatically get a clean 4-level grayscale refresh with zero ghosting.
- **Background pre-rendering:** Pre-renders the next page and pre-indexes the next chapter while you read so page turns feel immediate.
- **Book-grade typography:** Knuth-Plass line justification, hyphenation with ladder penalties, optical hanging punctuation, and KFX-style micro-typography.
- **Always-visible reading-time ETA:** Long chapter titles in the status bar truncate cleanly (`Very Long Chapter... · ~12m`) so your estimated time remaining never gets cut off.
- **Manual full-refresh shortcut:** Hold **Select** (~400 ms) on any page to trigger a clean full-screen refresh on demand.

### 6. Smart Predictive Keyboard ("Magnetic Cursor")
Typing on a 4-button e-reader is much faster with built-in word prediction:
- **Magnetic Cursor:** Uses a 3-tier word-prefix dictionary and 96 trigrams to nudge cursor movement toward the most likely next letter, Space, or OK.
- **Hold shortcuts:** Hold Left/Right to jump rows Up/Down without extra taps.

---

## Benchmarks

All numbers below were measured directly on Xteink X4 hardware (ESP32-C3 @ 160 MHz, 320 KB RAM) or verified against `libjpeg` on macOS:

| Benchmark | Stock / Before | This Build | Improvement |
|---|---|---|---|
| **UI screen refresh** | `416 ms` | **`207 ms`** | **2.0× faster** (`-209 ms`) |
| **UI software + SPI overhead** | Blocking redraw + `35 ms` sleep | **`8–17 ms`** | Instant input response |
| **Button scroll repeat rate** | `2.0 Hz` (`500 ms`) | **`~4.5 Hz`** (`220 ms`) | **2.25× faster** scrolling |
| **Normal text page turn** | `687 ms` | **`~645 ms`** | **`-43 ms`** (2-plane async gray) |
| **Text page turn after an image** | `1,970–2,072 ms` | **`~645 ms`** | **3.2× faster** (`-1.38 s`) |
| **Image resample & dither CPU time** | `~250–350 ms` | **`~40–50 ms`** | **6–8× faster** |
| **SD card writes per cached image** | `380` writes (`2–6+ s` stall) | **`23`** burst writes | **~16× fewer** SD flushes |
| **Progressive JPEG resolution** | `1/8` scale (blurry upscale) | **Full native resolution** | **64× more pixels** decoded |
| **Progressive JPEG accuracy vs `libjpeg`** | Blurry 1/8 DC-only | **`MAE = 0.000`** (drawings) / **`0.005`** (cover) | Bit-for-bit on tested illustrations |
| **Progressive JPEG memory footprint** | ~6+ MB (standard decoder) | **`19–39 KB` RAM**, **`<256 B` stack** | Runs smoothly on 320 KB ESP32-C3 |
| **Unified cover/image pipeline RAM** | — | **`~6.5 KB`** (480 px width) | Shared across JPEG, PNG, GIF & BMP |
| **Wi-Fi RX buffers & TCP window** | `4` static / `12` dynamic, default window, `2 ms` read stall | **`8` static / `24` dynamic, `24 KB` TCP window, `0 ms` stall** | Plus `32 KB` SD download buffer + streaming gzip |
| **Firmware size (`default` build)** | — | **16.4% RAM** (`53.6 KB`) · **71.0% Flash** (`4.65 MB`) | Plenty of headroom |

---

## Building & Flashing (Xteink X4)

```bash
pio run -e default

# Flash over USB-C (macOS example)
PORT=$(ls /dev/cu.usbmodem* | head -n 1)
python -m esptool --chip esp32c3 --port "$PORT" --baud 921600 \
  --before default-reset --after hard-reset \
  write-flash -z --flash-mode dio --flash-freq 80m --flash-size 16MB \
  0x10000 .pio/build/default/firmware.bin
```

---

Based on [CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader). See [USER_GUIDE.md](USER_GUIDE.md) for general CrossPoint usage and features.
