<img src="assets/icon.svg" width="64" height="64" alt="React Video Loader">

# React Video Loader

> [!WARNING]
> **ALPHA BUILD — v0.1**
> This is an early **Alpha (v0.1)** release. Things may be buggy or change between updates.

Paste any video link (YouTube, TikTok, X/Twitter, Reddit, Twitch clips, Instagram, Vimeo, and more) straight into OBS Studio and react to it with **instant pause/play, buttery-smooth scrubbing, and one-click delete** — no messy browser windows, no ads, and no leftover video files clogging your hard drive!

---

## How to Install (Super Easy)

Go to the [**Releases**](../../releases) page on the right side of this repo, download the file for your computer, and follow the 3 steps below:

### Windows
1. Download **`ReactVideoLoader-v0.1.0-alpha-Windows-Installer.exe`**.
2. **Double-click it** and click **Next → Install → Finish**.
3. **Restart OBS Studio**. Done!

*(Prefer no installer? Download the Windows Portable `.zip`, unzip it, and double-click `Install-Windows.bat`.)*

### macOS (Apple Silicon & Intel)
1. Download **`ReactVideoLoader-v0.1.0-alpha-macOS-Universal-Installer.pkg`**.
2. **Double-click it** and click **Continue → Install**. *(If macOS says the developer is unidentified, right-click the `.pkg` → click **Open** → **Open**.)*
3. **Restart OBS Studio**. Done!

### Linux
- **Ubuntu / Debian / Linux Mint / Pop!_OS**:
  1. Download **`ReactVideoLoader-v0.1.0-alpha-Linux-x86_64.deb`**.
  2. Double-click it (or run `sudo apt install ./ReactVideoLoader-*-Linux-x86_64.deb`).
  3. **Restart OBS Studio**. Done!
- **Arch / Fedora / SteamOS / Flatpak OBS / Other**:
  1. Download **`ReactVideoLoader-v0.1.0-alpha-Linux-x86_64.tar.gz`** and extract it.
  2. Open a terminal in the extracted folder and run `./install.sh` *(automatically detects both normal OBS and Flatpak OBS!)*.
  3. **Restart OBS Studio**. Done!

---

## How to Use It

You can use **React Video Loader** in two super easy ways — pick whichever you like best!

### Way 1: Using the Dock (Easiest!)
1. In OBS Studio's top menu, click **Docks → React Video Loader**.
2. Drag the dock wherever you want on your OBS screen.
3. **Paste a video link** into the box at the top.
4. Click one of the two load buttons:
   - **Load video into RAM** — fastest and smoothest! Keeps the video in memory (nothing saved to your drive).
   - **Load video into temporary storage** — use this if you have lower RAM or are loading a super long video. Still deletes itself automatically when you're done!
5. That's it! It downloads in the background, automatically creates a **React Video Loader** source in your scene if you don't have one yet, and starts playing!

> [!TIP]
> **Can't hear the video in your headphones?**
> Click the **Monitor** button at the bottom of the dock so OBS plays the sound to your headphones too!

### Way 2: Directly Inside a Source
1. In OBS **Sources**, click **+** → **React Video Loader** → **OK**.
2. Double-click the source to open its **Properties**.
3. Paste any video link into **Video URL** and click **Load video into RAM** or **Load video into temporary storage**.
4. You'll see the download progress right inside the Properties window (viewers on stream **never** see progress text or error messages!).

---

## Playback Controls

- **Play / Pause**: Click the Play/Pause button in the dock or on the OBS source toolbar right below your preview.
- **Scrubbing**: Click or drag anywhere on the timeline bar to jump around smoothly.
- **Skip**: Use **-5s**, **+5s**, or **|<<** (restart).
- **Speed & Loop**: Change playback speed (`0.5x` to `2.0x`) or toggle **Loop**.
- **Delete Video**: Click the **Trash Bin** icon (in the dock or on the OBS toolbar), click **Delete video** in Source Properties, or press the `Delete` key on a video in the dock list. It asks to confirm, stops playback, clears the video from stream, and frees your RAM / temp file immediately.
- **Queue Next Video**: While reacting to one video, click **+ Queue (RAM)** or **+ Queue (Temp)** to preload the next link in the background, then double-click it in the list when ready!

---

## "YouTube says Sign in to confirm you're not a bot!"

Sometimes YouTube asks for sign-in cookies. If that happens:
1. An **Auto Setup YouTube Cookies** button will automatically pop up right below the error message.
2. Click it!
   - If you use **Firefox**, it grabs your existing YouTube login automatically.
   - If you use **Brave / Chrome / Edge**, a normal browser window opens to YouTube Sign-In — log in once, and the moment YouTube loads, your cookies save automatically and the window closes.
3. Click **Load** again and your video will play!

---

## Optional: Hotkeys & Settings

- **Hotkeys**: Go to **OBS Settings → Hotkeys** and search **`React Video Loader`** to bind keys for **Play/Pause**, **Rewind 5s**, **Forward 5s**, **Restart**, **Paste URL & Play**, and **Delete Current Video**.
- **Updating `yt-dlp`**: If YouTube or another site changes and downloads suddenly fail, click **Settings** in the dock and click **Download / Update yt-dlp** — no reinstall needed!

---

## For Developers

Want to see how the RAM streaming, GPU pre-calculation, playback clock, and cross-platform build system work under the hood? Check out **[ARCHITECTURE.md](ARCHITECTURE.md)**.

## License

Licensed under the **GNU Affero General Public License v3.0 (AGPL-3.0)** — see [LICENSE](LICENSE) for details.
