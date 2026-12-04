# THIS IS A WORK IN PROGRESS

# GoldenEye 007 PC Recompilation

A native PC recompilation of the Xbox 360 version of GoldenEye 007.

## A quick note

I've been getting a lot of hate over this project, so I want to address it once and move on.

This started because I love GoldenEye and wanted to see it running natively on PC. That's it. It's a hobby project that I've spent a lot of my free time working on.

Yes, AI was used during development. I'm not hiding that. AI can help write code, explain things, and speed up development, but it doesn't magically build a project on its own. Every bug still has to be tracked down, every feature still has to be implemented, and every broken build still has to be fixed by a human being.

If AI-assisted development isn't your thing, that's completely fine. But calling the project worthless because AI was involved misses the point. The goal has always been to get a game I care about running properly on PC and share that work with people who are interested.

Anyway, enough of that.

## Installation

### Windows (prebuilt)

1. Create a folder called `assets` next to the executable.
2. Put the game files inside the `assets` folder.
3. Run `ge.exe`.

### Linux (build from source)

There is no prebuilt Linux release, so you build it yourself. You need your own copy of the Xbox 360 (XBLA) version of the game.

**1. Install the build tools.** On Fedora:

```sh
sudo dnf install git clang cmake ninja-build python3 vulkan-loader-devel openxr-devel
```

(On other distributions, install the equivalents. `openxr-devel` is only needed for VR. Without it the game builds without VR support.)

**2. Get the sources side by side.** The game expects the SDK in a folder named `rexglue-sdk-author` next to it:

```sh
mkdir goldeneye && cd goldeneye
git clone https://github.com/clayu/GoldenEye-Recomp.git
git clone https://github.com/clayu/GoldenEye-Recomp-rexglue.git rexglue-sdk-author
```

The SDK is a fork of the original author's ReXGlue SDK fork with the GoldenEye fixes, Linux fixes and the VR/stereo support this game needs. The upstream ReXGlue SDK will not work.

**3. Add your game files.** Extract the game into `GoldenEye-Recomp/assets/`, so that `assets/default.xex` exists next to the rest of the game's files.

**4. Build the SDK's `rexglue` tool:**

```sh
cd rexglue-sdk-author
cmake --preset linux-amd64
cmake --build out/build/linux-amd64 --config Release --target rexglue
cd ..
```

**5. Recompile the game code from your XEX.** This creates `GoldenEye-Recomp/generated/`, which is not in the repository because it is derived from the game:

```sh
cd GoldenEye-Recomp
../rexglue-sdk-author/out/linux-amd64/rexglue codegen ge_manifest.toml
```

**6. Build the game:**

```sh
cmake --preset linux-amd64-release
cmake --build --preset linux-amd64-release
```

The first build takes a while. The game ends up in `out/build/linux-amd64-release/GoldenEye`.

**7. Run it** from the `GoldenEye-Recomp` folder:

```sh
./out/build/linux-amd64-release/GoldenEye --game_data_root=assets
```

## VR (Meta Quest, Linux)

The Linux build can run the game in head-tracked stereo VR on a Meta Quest 3 or 3S. It streams to the headset over Wi-Fi with [WiVRn](https://github.com/WiVRn/WiVRn). Your head turns the camera, the right controller aims the gun, and the image is rendered for each eye.

### Setup

1. **Install the WiVRn server from Flathub.** The headset app and the PC server must be the exact same version, or the headset reports "incompatible". Distribution packages are often older than the headset app, so use Flathub:

   ```sh
   flatpak install --user flathub io.github.wivrn.wivrn
   ```

2. **Install the WiVRn app on the Quest** from the Meta store.
3. **Make the game start when the headset connects:** in `~/.var/app/io.github.wivrn.wivrn/config/wivrn/config.json`, set `"application"` to the full path of `GoldenEye-Recomp/vr-launch.sh`. WiVRn reads this file only when it starts.
4. **Start the server:**

   ```sh
   flatpak run --command=wivrn-server io.github.wivrn.wivrn
   ```

5. **In the headset,** open WiVRn and connect to your PC. The game starts by itself. If it doesn't, use "Start application" in the headset.

`vr-launch.sh` runs the most recent build under `out/build/` with VR enabled. To run it by hand, start the WiVRn server first, then run `./vr-launch.sh`.

**Network:** wired ethernet for the PC and 5 GHz or 6 GHz Wi-Fi for the headset. Packet loss on the Wi-Fi link makes WiVRn drop the stream every few minutes ("waiting for an application"). A dedicated access point near the play area, plugged into the PC, works best.

### Controls

| Quest controller | Action |
|---|---|
| Right controller | Aim the gun (green ring = where shots land) |
| Right trigger or right grip | Fire |
| Left trigger | Aim mode |
| Left stick | Move |
| Right stick | Turn |
| A | Open doors / use |
| B | Reload |
| X | Switch weapon |
| Y | Switch item |
| Left grip | Switch graphics quality |
| Left stick click | Watch (pause menu) |

Menus, the watch and cutscenes appear on a flat screen in front of you. Gameplay is full VR.

### Settings

These can be passed on the command line (for example `./vr-launch.sh --ge_vr_hud_scale=0.75`) or set in the game's config file:

| Setting | Default | What it does |
|---|---|---|
| `ge_vr_ipd_mm` | 64 | Eye distance in millimetres (stereo strength) |
| `ge_vr_world_scale` | 28 | Game units per metre (world size) |
| `ge_vr_fov` | 95 (in `vr-launch.sh`) | Rendered field of view in degrees |
| `ge_vr_hud_scale` | 0.8 | Pulls the HUD toward the centre (1 = the game's own placement) |
| `ge_vr_screen_width` / `ge_vr_screen_distance` | 2.4 / 2.0 | Size and distance (metres) of the flat screen for menus and cutscenes |
| `ge_vr_aim_smooth_min_hz` / `ge_vr_aim_smooth_beta` | 1.0 / 0.15 | Aim smoothing: lower = steadier, higher = more responsive |
| `ge_vr_reticle` | true | Show the green aiming ring |

## Features

* Native PC executable
* Keyboard and mouse support
* Online multiplayer
* Graphics settings
* Post-processing effects
* Higher FPS gameplay

## Online

To play online, someone needs to run a server.

1. Open `ESC -> ONLINE`
2. Enter your username, server address, and port
3. Enable online play
4. Save and restart
5. Host or join a match

## Building

If you want to build from source you'll need:

* ReXGlue SDK (the GoldenEye fork: see the Linux steps above)
* CMake
* Visual Studio / MSVC (Windows) or Clang and Ninja (Linux)
* Python 3
* Your own game files

On Linux, follow the step-by-step instructions under **Installation → Linux**.

## Known Issues

* AMD GPUs may crash or fail to boot the game.
* AMD compatibility is currently being worked on.

Please report any issues you find.


## Legal

This repository does not contain any game assets, game code, ROMs, XEX files, textures, audio, or other copyrighted material.

You must provide your own game files.

## License

Released under The Unlicense.
