## Crackdown PC Port - Co-op Edition

An unofficial fan fork of [saulob's Crackdown PC port](https://github.com/saulob/crackdown-xbox360-recompiled) with
two-player local co-op on one PC and a much busier city. **No game files are included**: you need your own
Crackdown disc for Xbox 360 (the original release, title ID `4D5307DC`) **and your own Title Update 6 package**,
installed on the launcher's DLC page. The co-op fixes and the city mods only run with Title Update 6.

### What's new compared with the original port
- Local co-op on one PC: two copies linked by emulated System Link, one controller each, two monitors or split screen.
- Co-op desync and stall fixes, with a per-tick authority resync so the two games stay in step.
- Up to 255 cars (about 190 driving); the original game holds 32. Cars stay alive out to 150 m.
- Larger GPU command ring: removes the ~60 ms freezes in busy streets.
- Pedestrians up to 6000, traffic up to 1000%, explosions up to "Nuclear".
- Gang and Agency heat (5 stars), gang cars that chase you.
- `Co-op Settings` window; world settings always go to both players together.

### Install
1. Extract `Crackdown-Coop-<version>.zip` to a folder you can write to (an internal SSD is best).
2. Run `A\crackdown.exe`, install the game from your disc image, then install Title Update 6 (and any DLC) on the
   DLC page. Close it.
3. Run `Setup Co-op.bat`, then `Co-op Settings.bat` > **Save and start**.
4. In game: Campaign > Play Now - Co-op > System Link. Player 1 hosts, Player 2 joins.

See `HOW TO PLAY.txt` in the zip for the details.

### Known issues
- 255 cars needs a strong CPU: each player's game runs the whole city. 128 is the safe choice on most PCs.
- The first visit to an area hitches while its shaders are built.
- Windows may warn the first time you run the program, because it is not digitally signed.

### Credits
saulob and the original port's contributors; the ReXGlue SDK (derived in part from Xenia); Unowa001/crackdown-recomp;
TekRantGaming's TRG Launcher; cranebeaker/coop-anything; and the open-source libraries listed in `A\licenses`.
Crackdown is by Realtime Worlds and Microsoft Game Studios. This project is not affiliated with or endorsed by them.
