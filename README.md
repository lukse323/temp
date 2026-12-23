# Crash Bandicoot N. Sane Trilogy: Unofficial PC Patch

A fix for the PC version of Crash Bandicoot N. Sane Trilogy. It lets the game run above 60 FPS while playing exactly as
it does at 60, removes differences from one launch to the next, and fixes a set of bugs in the original game. It adds
no content and changes no mechanics: every glitch stays, and random events stay random.

Works with the **Steam** version and the **Xbox app / PC Game Pass** version (v1.0.3.0).

![N. Sanity Beach with the fix's FPS counter](images/gameplay.jpg)

**[Download the latest release](../../releases/latest)**

> Unofficial. Not made, supported or endorsed by Activision, Vicarious Visions or Toys for Bob.

## Install

1. Download `crash-nst-fix-v1.0.9.zip` from the [latest release](../../releases/latest).
2. Open the game's folder:
   - **Steam:** in your library, right-click the game, then *Manage* > *Browse local files*.
   - **Xbox app:** `C:\XboxGames\Crash Bandicoot- N. Sane Trilogy\Content` (or the `XboxGames` folder on the drive
     you installed the game to).
3. Copy `dxgi.dll` into it, next to `CrashBandicootNSaneTrilogy.exe`.
4. Start the game as usual.

The FPS counter in the top-left corner, in the game's own font, means the fix is running. It cannot be turned off, and
it turns red while **Uncapped Physics** is in effect. The start screen also shows its version (`V1.0.9`) in the
bottom-left corner.

![The start screen with the version and the FPS counter](images/start-screen.jpg)

## Settings

The fix adds nothing to the game's menus. The game's own **MAX FPS** option in *Graphics Options* now goes above 60
(Unlimited on first launch). Changes take effect right away and are remembered the next time you play. A RivaTuner
(RTSS) frame limit works too: the fix treats it like the game's own cap.

In your graphics driver (NVIDIA Control Panel or AMD Software), leave Vertical Sync on its default: "Use the 3D
application setting" (NVIDIA) or "Off, unless application specifies" (AMD). Don't force it On or Off. The game's own
VSync option does nothing with the fix: MAX FPS decides the frame rate and the timing.

With a second monitor that runs at a higher refresh rate than the game's monitor, Windows times every window by the
faster monitor and drops some of the game's pictures in windowed mode (the original game too). Play in *Windowed
Fullscreen* or *Fullscreen* there.

Everything else is in one file, `fix\settings.txt`, which the fix writes with the defaults the first time the game
starts. It is read only when the game starts, so nothing can change during a run: close the game before you edit it.
Delete it to get the defaults back.

- **Uncapped Physics:** `Off` or `On` (Off by default). When On, above 60 FPS the physics follow the frame rate, as in
  the unmodified game, and the FPS counter turns red while it is in effect. Caps of 60 and below are not affected.
- **FPS Counter:** `Left` or `Right` (Left by default), the top corner the counter sits in.
- **MAX FPS choices:** the values the MAX FPS option offers (Unlimited, 30 ... 720 by default). Keep only the values you
  want (for example `30, 60`) or add up to 32 values from 30 to 2000 (0 = Unlimited).

The fix creates the `fix` folder itself the first time the game starts. It holds everything the fix uses: the pictures
it makes from your own game files, your settings, and its log (`fix.log`: please include it with bug reports).

## What it fixes

### Above 60 FPS

- At any frame rate above 60, uncapped included, the game runs its gameplay in exact 1/60 s steps, and every frame is
  drawn between two states the game really computed (nothing is predicted). So the game plays exactly as it does at 60,
  physics and glitches included, while everything on screen moves smoothly: the camera (including screen shake),
  characters, cutscenes, broken crates, effects, water and wind, vehicles, the HUD, fog and lighting changes.
- Things the game breaks at the end of a step fall apart as at 60, for example the wooden fences in Boulders and
  Boulder Dash (Crash 1), whose planks went missing.
- Plane, jet ski and other vehicle levels start the same way every time.
- While a level loads, the game runs at 60, then goes back to your cap when gameplay starts.

### Smooth animated pictures, at every frame rate

- The HUD's spinning fruit and "?" crate, and the moving light patterns on the sea floor (Under Pressure, Deep
  Trouble), are short flipbooks that jumped from picture to picture. The fix adds pictures in between, made on your PC
  from the game's own files when the game starts (only the first time, a few seconds in the background at low
  priority, so the game doesn't stutter meanwhile), so they move smoothly. The crate's short pause once per turn is gone too. Nothing from the game comes with the fix: the pictures
  are made from your own game files.

### 30 to 60 FPS

- Every frame takes exactly the cap's own time step (1/30 s at 30, 1/60 s at 60) instead of your PC's slightly uneven
  frame times. Each cap keeps its own physics, so strategies for lower caps work as before.
- Loads and pauses no longer shift what happens after them.

### The same on every launch

In the original game some outcomes change from one launch to the next, depending on where things happen to sit in
memory or on the PC's clock. In these cases the fix makes the game take one outcome the original game itself gives,
every time. Random events are not touched: the game's random numbers work as in the original game.

- **Bad Analog:** a slide right after a spin no longer ignores the stick for about 0.2 s in some sessions.
- **Turning:** Crash's turning updates run in the same order every launch.
- **Move order:** Crash's moves (running, landing, sliding, turning) run in one fixed order every frame. For example, a
  spin against a wall in Eel Deal or Air Crash pushed Crash out by different amounts on different launches.
- **Script sounds:** scripts that wait for a sound to end (the Crash 3 hub portals, the Crash 2 Cortex fight, the
  Crash 3 underwater fans) now count the sound on the game's clock instead of the real one, so they go on at the same
  moment every time.

### Bugs in the original game

- **Future Tense:** no more freeze at the elevators (an online memory budget ran out, even offline).
- **Fire bowls (Native Fortress, The Great Gate):** no more freeze or crash when Crash is burnt just as he lands on one or stands on it.
  The flames took his body out of the physics in the middle of a step, which then went on with a number that no longer
  existed. This happened in the original game at any frame rate.
- **Rare crash while the game starts:** a few seconds in, about 1 start in 100 to 300. The level loader could look for a
  message a moment before it was there and went on with an empty one.
- **Time trials:** the "Enter your initials" screen after a new best online no longer leaks memory, which could crash
  the game after many new bests.
- **Time trials:** Crash's round shadow no longer disappears after a RESTART.
- **Stutter with some USB devices, such as microphones:** the game no longer scans every USB input device 10 times a
  second, only when a device is plugged in or removed.
- **Short freezes when a sound device comes or goes** (a webcam's microphone dropping out and back, a headset plugged
  into a controller, a monitor's HDMI sound turning on): the game rebuilt its whole sound output each time, with no
  picture for up to a tenth of a second. It now does that only when Windows' default playback device changes, so the
  sound still follows you to new headphones.
- **Start screen:** the short freeze when the start screen appears is half as long (a wait loop checked only every
  1/30 s).
- **Reverb:** a RESTART, QUIT or Game Over continue during the death animation no longer loses the level's reverb.
- **White screen with Bloom off (graphics preset Low):** the 3D picture no longer turns white, with menus and text still
  right, until a level is entered or left. The game still added the glow buffer to the picture with Bloom off, although
  nothing had drawn into it, so it showed whatever the graphics memory held before. That was mostly black, and now it
  always is.
- **Rising sounds:** a looping sound (the electric fences in Un-Bearable, for example) no longer plays higher each time
  you walk away and come back; it keeps its pitch.
- **Falling wind:** no longer keeps playing after a fall (for example after spinning into the bats at the start of The
  Lost City).
- **Tiny Tiger (Crash 2):** the platforms no longer flash white. A new propulsion ring under a platform could be drawn
  for one frame before the game coloured it; the fix's even frame timing made that happen every second.
- **Keyboard:** held keys no longer read as released for a moment.
- **Keyboard:** holding Jump speeds up the boxes at the end of a Crash 1 level, as the controller does.
- **Options menu:** fast mouse clicks no longer make values skip.
- **Makin' Waves:** the rower no longer flips to a wrong pose for one frame when the boat turns around.
- **Crash 3 pause menu:** its scanline animation keeps its speed at high frame rates and when the frame rate changes
  while paused.
- **Fullscreen:** no more black screen on monitors above 240 Hz, and it runs at your monitor's highest refresh rate.
- **Uneven motion at a cap equal to the refresh rate** (144 on 144 Hz, 165 on 165 Hz): the game hands its pictures to
  Windows the old way, with one buffer, and waiting for the monitor then made its frames start in uneven pairs. Every
  picture was still shown, but above 60 the motion stepped. The fix now makes the game's swap chain in Windows' modern
  flip model with two buffers, so every wait is even; the input delay stays the original game's.
- **Frame limiter:** a cap at your monitor's refresh rate (60 on 60 Hz) waits for the monitor, as in the original
  game, while the game keeps up; a cap that evenly divides it (30 on 60 Hz, 60 on 120 Hz) follows the monitor's own
  beat, so every picture stays on screen equally long; any other cap is held steadily with the fix's own timer.
  The timing stays in step with the monitor over long sessions, after switching between window and fullscreen, and
  when the driver forces VSync off.
- **PlayStation controllers (Steam):** the game asks Steam only once which controller is plugged in; if Steam had not
  named it yet, the game showed Xbox button prompts for the whole session. The fix asks again until Steam answers.
- **Lower input delay:** the game queues at most 1 frame ahead instead of Windows' default of 3.

### Added

- An FPS counter in the game's own font (always shown; turns red while Uncapped Physics is in effect), on the left or
  right (`fix\settings.txt`).
- The version on the start screen, so a screenshot or video shows which version was used.

## Questions

**Does it change gameplay?** Only where the original game gives different results from one launch to the next or
between frame rates, and then it always takes one of the original game's own outcomes. Glitches and mechanics are
untouched.

**Can I use it for speedruns?** That's up to each leaderboard. Check its rules.

**Other versions of the game?** Only the Steam version and the Xbox app version (v1.0.3.0) are supported. On any other
version the fix turns itself off completely, with no fixes and no counter, so a counter on screen always means it is
running properly.

**RTSS, MSI Afterburner, the Steam overlay, OBS?** They all work with it. In OBS use *Game Capture*: the FPS counter is in
the recording without any extra option. *Window Capture* with the method *BitBlt* shows a frozen picture (Windows does not
pass a modern game window's pictures on to it), and with the method *Windows 10* an old picture can flash in between on
some PCs, in other games too. (Xbox version up to V1.0.7: with RTSS running, the
game crashed when its window changed size a second time. Fixed in V1.0.8.)

**No counter?** Look in `fix\fix.log`: it says what went wrong.

## How it works

`dxgi.dll` sits next to the game and passes everything on to Windows' own `dxgi.dll`. When the game starts, the fix
checks which version is running, checks every place it changes in the game's code byte for byte, and only then makes
its changes, in memory. No game file is modified. If a place doesn't match, that one fix stays off and the log says so.

## Build it yourself

The release is built from the `src` folder:

1. Install Visual Studio 2026 with *Desktop development with C++* and the Windows SDK 10.0.26100. For another
   version, change the `vcvarsall.bat` path at the top of `src\build_release.cmd`.
2. Run `src\build_release.cmd`. The result is `src\release\dxgi.dll`.

## Thanks

A special thanks to [kumoshee](https://github.com/kumoshee), who found most of the problems this fix solves: it would
have been much harder without him. Thanks also to everyone else who tested it: Austin,
[oimobatake](https://github.com/oimobatake), Krisuchu, McCrodi, Raikzer and Miko.

## License

The fix is free software under the [GNU General Public License v3.0](LICENSE): you may use, change and share it, and
anyone who shares a changed version must share its source code under the same license.

It uses [MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-Clause License, Copyright (C) 2009-2017 Tsuda
Kageyu), in `src/third_party/minhook`. Its license is in `LICENSE-MinHook.txt`.
