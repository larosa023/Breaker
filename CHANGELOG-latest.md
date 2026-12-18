## Breaker 1.4.1

### Smoother motion everywhere
Every animation now moves in step with your screen, in both the Control Center and Fluent+ looks: page changes, scrolling, switches, tile lift and press, the settings flash and the springy motion.

- **Matches your display:** motion used to tick on a coarse Windows timer (about 64 times a second, unevenly), which could look slightly jittery on a 60 Hz screen and wasted a high refresh screen. Breaker now draws one frame per screen refresh, so it's a steady 60 fps on a 60 Hz monitor and 120 or 144 fps on faster ones.
- **Same speed on every screen:** each animation now moves by the real time between frames, so it takes the same time at any refresh rate or when the PC is busy.
- **Less work per frame:** text widths are remembered instead of measured again on every frame, and the page fade reuses one drawing layer instead of making a new one each frame.
- **Idles properly:** nothing is redrawn once motion stops, or while Breaker is minimized or hidden. The "working..." dots under a busy message tick on their own slow timer instead of keeping the whole window animating.

## Breaker 1.4.0

### New look: Control Center
Breaker has a fresh design, inspired by the tiles in phone control centers.

- **Sidebar:** every section has its own colored icon, and the selected one is easy to spot.
- **Title strip:** back, forward and a rounded search box sit at the top of the window.
- **Home:** three cards at the top show your screen time today, PC Checkup and changes this week; click one to open it. Quick toggles are big tiles with an icon that fill with color when they're on.
- **Settings pages:** each page has its section's icon next to the title, and settings are grouped into rounded cards instead of one box per setting. Switches, menus and buttons are rounder too.
- **Motion:** pages grow in with a small spring, switches bounce into place, and tiles lift when you point at them and squish a little when you click.
- Corner radius, density, animation speed and every theme still apply. Dark and Light get slightly deeper, cooler colors.

### Prefer the old look?
**Breaker settings → Appearance → Look** switches between **Control Center** and **Fluent+**, the classic list that looks like Windows Settings.

## Breaker 1.3.1

### Fixed
- **Doubled title bar buttons:** with the Mica or Acrylic look, Windows drew its own minimize, maximize and close buttons underneath Breaker's. They lined up while the window was normal size, but showed twice (slightly apart) when it was maximized. Windows' copies are gone now.
- Right-clicking the title bar still opens the window menu (Restore, Move, Size, Minimize, Maximize, Close), and Alt+F4 still closes Breaker.

## Breaker 1.3.0

### New: Clean up
A new **Clean up** page under **System** frees space without a separate tool.

- **Sizes first:** each kind of leftover is measured and shown with its size and a bar, and the top of the page shows how much your picks add up to.
- **What it can clear:** your temp files, Windows' temp folder, Windows Update downloads, Delivery Optimization's cache, thumbnails, crash dumps, shader caches (DirectX, NVIDIA, AMD and Intel), the Recycle Bin and old Windows installations (`Windows.old`).
- **Nothing goes until you press Clean:** Breaker lists what will be deleted and how much, asks once, then reports how much space came back. Shader caches, the Recycle Bin and old Windows installations are off until you pick them.
- **Careful by default:** temp files younger than a day are kept, files in use are skipped, and links and junctions are never followed. Administrator permission is asked for only when a Windows folder is picked.

### New: App updates
**Apps → Updates** lists every program with a newer version, found with winget (the Windows Package Manager).

- **Update one, or Update all:** updates run one after another in the background, silently, so you can keep using Breaker. Each row shows Waiting, Updating, Updated or why it didn't update.
- Like winget itself, updating accepts each app's license terms, and some installers ask for administrator permission.
- If winget isn't on the PC, the page links to App Installer in the Microsoft Store.

### New: Startup speed
**Apps → Startup speed** shows how long your PC takes to start, from the timings Windows keeps for every start.

- **The last start** (until the desktop, and the background work after it), a **chart of recent starts** with the average, and the time spent in the BIOS.
- **What slowed it down:** the apps, drivers and services Windows flagged over your last 10 starts, with how much time each added.
- **A switch next to each slow app** that starts from your startup list. It's the same switch as the Startup page, so it can be undone.
- Windows keeps these timings in a log only administrators can read, so Breaker reads it once with your permission and remembers what it found.

### Also
- Search finds the new pages ("clean", "winget", "boot time"), and the Storage page links to Clean up.
