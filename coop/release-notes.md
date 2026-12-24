## Crackdown PC Port - Split Screen and Local Co-op Edition

Play Crackdown split screen on one PC: two-player local co-op, a much busier city and bigger explosions. This is an
unofficial fan fork of [saulob's Crackdown PC port](https://github.com/saulob/crackdown-xbox360-recompiled), now based
on **v1.1.0**.

**No game files are included.** You need your own Crackdown disc for Xbox 360 (title ID `4D5307DC`) and your own Title
Update 6 package. The co-op fixes and the city mods only run with Title Update 6.

### New in this version
- **Everything in saulob's v1.1.0**: the Field of View slider, Local Network co-op, fixed menu and HUD text at 4K, and
  the newer ReXGlue SDK 0.15.0. See the
  [v1.1.0 notes](https://github.com/saulob/crackdown-xbox360-recompiled/releases/tag/v1.1.0).
- **Running down stairs and hills no longer speeds you up** at more than 30 FPS. On one staircase at the 120 FPS setting,
  top speed was 18.9 m/s and is now 10.6, about the same as at 30 FPS. This fix is not in saulob's v1.1.0; it has been
  sent to him.
- **Co-op runs at 30 FPS by default.** Both games share one speed, so a PC that can't hold 60 in both runs the game in
  slow motion. To try 60, put `coop_fps = 60` in `launcher.ini`. Solo play keeps its own frame rate.
- **New settings menu**: `Co-op Settings.bat` has a new look and also works with an Xbox controller or the keyboard. The settings are the same.
- **The co-op menu has changed**: it is now Campaign > Play Now - Co-op > Host/Join Local Network Game.

### Install
1. Extract the zip to a new folder you can write to (an internal SSD is best).
2. Run `A\crackdown.exe`, install the game from your disc image, then install Title Update 6 (and any DLC) on the DLC
   page. Close it.
3. Run `Setup Co-op.bat`, then `Co-op Settings.bat` > **Save and start**.
4. In game: Campaign > Play Now - Co-op > Host/Join Local Network Game. Player 1 hosts, Player 2 joins.

`HOW TO PLAY.txt` in the zip has the details.

### Known issues
- Big fights can slow the game down for a moment when the PC can't keep both games at 30. Fewer pedestrians and 1x render
  resolution help.
- 255 cars needs a strong CPU, because each player's game runs the whole city. 128 is the default.
- The first visit to an area hitches while its shaders are built.
- Windows may warn the first time you run the program, because it is not digitally signed.

### Credits
saulob and the original port's contributors; the ReXGlue SDK (derived in part from Xenia); Unowa001/crackdown-recomp;
TekRantGaming's TRG Launcher; cranebeaker/coop-anything; and the open-source libraries listed in `A\licenses`.
Crackdown is by Realtime Worlds and Microsoft Game Studios. This project is not affiliated with or endorsed by them.
