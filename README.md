# Ninja Discord Auto Crop

[![VirusTotal: 0/65 for 0.1.0-beta3](https://img.shields.io/badge/VirusTotal-0%2F65%20clean-brightgreen?logo=virustotal)](https://www.virustotal.com/gui/file/114412be3c12a83a28e50c4c7a41555715227392307fbdc1157784a98350fb95/detection)

Put every person from a Discord call into your OBS scene as their own source.

You capture the Discord window once. The plugin finds each participant's tile in it and gives you
`Discord Participant 1`, `2`, `3`… as normal OBS sources: move them, resize them, put a frame
around them, use them in as many scenes as you like. When someone joins or leaves, the crops follow.

![A Discord call capture on the left, the same participants laid out freely in an OBS scene on the right](docs/images/before-after.png)

It all happens inside OBS: no browser source, no companion app, no websocket, nothing written to
disk. The capture is drawn once per frame and each participant is a GPU crop of it, so adding
participants adds almost nothing.

> The screenshots on this page use the synthetic Discord frames from the test harness, not a real
> call.

---

## Getting started

You need **OBS Studio 33** on Windows.

1. Copy the plugin into `C:\ProgramData\obs-studio\plugins\` (see [Installing](#installing)) and
   restart OBS.
2. Add your Discord window capture as usual.
3. Open **Docks → Discord Video Splitter** and pick that capture as the input source.

   ![The General tab of the dock: input source, Analyze Now, and the detection status](docs/images/dock-general.png)

4. In the **Participants** tab, press **Create Participant Sources**, then add the ones you want to
   your scenes.
5. That's it. The plugin re-checks the layout every few seconds; press **Analyze Now** if you don't
   want to wait.

![OBS with a scene built from four Discord Participant sources](docs/images/obs-overview.png)

### Keep the right person in the right spot

By default, participants are numbered in reading order: top-left is 1, then left to right, row by
row. When someone leaves, everyone after them shifts by one.

To stop that, get everyone where you want them and press **Capture All Current Participants**. The
plugin remembers what each tile looks like, so `Discord Participant 3` stays the same person even
when Discord rearranges the grid. If it gets someone wrong, turn on **Debug mode**, select the slot,
and use **Assign to Selected Slot**.

![The Participants tab with the slot list and the debug preview showing four detected tiles](docs/images/dock-participants.png)

The fingerprints are small numeric signatures stored in the plugin's settings. No image of anyone
is ever saved, and there is no face recognition.

### Useful settings

* **Source size** (on each participant source): follow the tile, or keep a fixed size such as
  1280 × 720 so your scene layout never moves.
* **When no tile is assigned**: render transparent, hold the last crop, or show the whole capture.
* **Aspect ratio handling** and **Padding inside the tile**: trim every participant to the same
  shape.
* **Analysis** tab: automatic or manual mode, how often to check, and how cautious to be before
  changing the layout.

---

## Good to know

* **Dark theme only** for now.
* **Tiles need a visible gap** between them. If your Discord window is small, raise
  **Analysis width**.
* **Screen shares and spotlight layouts** work, but with lower confidence; you may need to lower
  **Minimum confidence**.
* **Joins and leaves take a few seconds** (about 8 to 10 with the defaults), on purpose, so a
  flicker in Discord doesn't tear your scene apart. Resizing the Discord window is picked up in
  under a second.
* **Recognition is a best guess.** Big lighting or camera changes can confuse it; capture a
  participant in a few situations (camera on, camera off) if they switch often. When unsure, the
  plugin leaves the slot empty rather than show the wrong person.
* **Not yet tried on a live Discord call.** It is tested against faithful reconstructions of
  Discord windows (432 detection scenarios plus a live OBS harness). The debug preview is there
  for that first real check.
* **Windows only** has been built and tested.

---

## Installing

Copy these three files (create the folders):

```
C:\ProgramData\obs-studio\plugins\ninja-discord-auto-crop\ninja-discord-auto-crop.dll
C:\ProgramData\obs-studio\plugins\ninja-discord-auto-crop\data\locale\en-US.ini
C:\ProgramData\obs-studio\plugins\ninja-discord-auto-crop\data\manifest.json
```

OBS must be closed while you copy. If you have an older copy under `...\bin\64bit\`, delete it: OBS 33
marks that location as *Legacy*.

## Building

Visual Studio 2022 (C++ workload), CMake **3.28+** (the one bundled with Visual Studio is too old)
and Git. Qt and libobs are downloaded on the first configure (about 1 GB, a few minutes).

```bash
cmake --preset windows-x64
```

```bash
cmake --build --preset windows-x64
```

```bash
cmake --install build_x64 --config RelWithDebInfo
```

How it works inside, the tests, and the roadmap are in [docs/TECHNICAL.md](docs/TECHNICAL.md).

---

## Licence

GPL-2.0-or-later, like OBS Studio. See [LICENSE](LICENSE).

Ninja Discord Auto Crop is an independent project by JDR Ninja, not affiliated with, endorsed by or
sponsored by Discord Inc. or the OBS Project. Discord and OBS Studio are trademarks of their
respective owners and are named here only to describe what the plugin works with.
